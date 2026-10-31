// =============================================================================
// pt-capability.cpp — 逐逻辑处理器枚举 Intel PT 能力，判断「全核是否同构」
//
// 合同来源（唯一权威）：
//   Intel SDM Vol.3C §36.3.1
//     · Table 36-11  CPUID.14H.00H  —— EAX 最大子叶 / EBX 能力位 / ECX 输出方案位
//     · Table 36-12  CPUID.14H.01H  —— RANGECNT / MTCFreq / CycThresh / PSBFreq 编码位图
//     · §36.3.1.1    RIP vs LIP（ECX[31]）—— 决定 IP 过滤比较基准与解码器行为
//   PT 存在性：CPUID.07H.00H:EBX[25] == 1（§36.3.1 第一句）
//   CORE_TYPE：CPUID.1AH.00H:EAX[31:24]（Vol.1 Table 21-63）
//               0x20 = Intel Atom（E 核）  0x40 = Intel Core（P 核）
//
// 为什么要做：
//   异构封装（P/E/LPE 混合）上，同一份 PT 配置可能在某些核上 #GP。手册对
//   每一处 #GP 条件都给了明确的 CPUID 判据（Table 36-11/36-12 的 Behavior 列），
//   所以「配置前逐核查 CPUID」不是保险，是契约要求。
//   本工具只读 CPUID，不碰任何 MSR —— 不需要 root，也没有副作用。
//
// 绑定方式：
//   sched_setaffinity(单核) → 等到 sched_getcpu()==目标核 → 执行 CPUID。
//   affinity 收成单核后任务不可能再迁移，因此校验一次即可。
// =============================================================================
#include <cpuid.h>
#include <sched.h>
#include <unistd.h>

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>
#include <map>
#include <algorithm>

namespace {

// ── CPUID.14H.00H:EAX 最大子叶 ────────────────────────────────────────────
// ── CPUID.14H.00H:EBX 能力位（Table 36-11）──────────────────────────────
struct bit_name {
    uint32_t    bit;
    const char *name;
};

constexpr bit_name k_ebx0_bits[] = {
    {0, "CR3 filtering（CR3Filter / CR3_MATCH）"},
    {1, "Configurable PSB + Cycle-Accurate（PSBFreq / CYCEn / PacketByteCnt）"},
    {2, "IP filtering + TraceStop（ADDRn_*, 且热复位保留 PT MSR）"},
    {3, "MTC packets（MTCEn / MTCFreq）"},
    {4, "PTWRITE（PTWEn / FUPonPTW）"},
    {5, "Power Event Trace（PwrEvtEn）"},
    {6, "PSB/PMI preservation（InjectPsbPmiOnEnable）"},
    {7, "Event Trace（EventEn）"},
    {8, "TNT disable（DisTNT）"},
};

constexpr bit_name k_ecx0_bits[] = {
    {0, "ToPA output（ToPA=1）"},
    {1, "ToPA 多输出项（MENTRY）"},
    {2, "Single-Range output（ToPA=0）"},
    {3, "Trace Transport Subsystem（FabricEn）"},
    {31, "IP payload = LIP（0 = RIP，见 §36.3.1.1）"},
};

// ── 单核采样结果 ──────────────────────────────────────────────────────────
struct sample {
    int      cpu       = -1;
    uint32_t apic_id   = 0;
    uint32_t fms       = 0;   // CPUID.01H:EAX（family/model/stepping 打包）
    uint32_t core_type = 0;   // CPUID.1AH:EAX[31:24]，0 = 叶不存在
    uint32_t native_model = 0; // CPUID.1AH:EAX[23:0]

    bool     pt_supported = false;  // CPUID.07H.00H:EBX[25]
    bool     leaf14       = false;  // 支持 PT 且 MAX_LEAF >= 0x14
    uint32_t max_sl = 0;            // 14H.00H:EAX
    uint32_t ebx0   = 0;            // 14H.00H:EBX
    uint32_t ecx0   = 0;            // 14H.00H:ECX
    uint32_t eax1   = 0;            // 14H.01H:EAX（仅当 max_sl >= 1）
    uint32_t ebx1   = 0;            // 14H.01H:EBX
};

struct named_field {
    std::string name;
    uint32_t    value;
};

// ── 绑定到指定逻辑处理器；成功返回 true ───────────────────────────────────
bool pin_to(int cpu)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (sched_setaffinity(0, sizeof(set), &set) != 0)
        return false;

    for (int i = 0; i < 500; ++i) {
        if (sched_getcpu() == cpu)
            return true;
        usleep(200);
    }
    return false;
}

uint32_t core_type_of(uint32_t eax)
{
    return (eax >> 24) & 0xFFu;
}

// ── 读一个核的全部能力 ────────────────────────────────────────────────────
bool read_one(int cpu, sample &s, int repeat)
{
    if (!pin_to(cpu)) {
        std::fprintf(stderr, "[warn] cpu %d: 绑定失败（离线？权限？），跳过\n", cpu);
        return false;
    }

    unsigned a = 0, b = 0, c = 0, d = 0;

    __cpuid(1, a, b, c, d);
    s.cpu       = cpu;
    s.fms       = a;
    s.apic_id   = b >> 24;

    const unsigned max_leaf = __get_cpuid_max(0, nullptr);
    if (max_leaf >= 0x1A) {
        __cpuid_count(0x1A, 0, a, b, c, d);
        s.core_type    = core_type_of(a);
        s.native_model = a & 0x00FFFFFFu;
    }

    if (max_leaf >= 7) {
        __cpuid_count(7, 0, a, b, c, d);
        s.pt_supported = ((b >> 25) & 1u) != 0;
    }

    if (s.pt_supported && max_leaf >= 0x14) {
        s.leaf14 = true;

        uint32_t max_sl = 0, ebx0 = 0, ecx0 = 0, eax1 = 0, ebx1 = 0;

        for (int k = 0; k < repeat; ++k) {
            __cpuid_count(0x14, 0, a, b, c, d);
            const uint32_t t_max = a, t_ebx = b, t_ecx = c;

            uint32_t t_eax1 = 0, t_ebx1 = 0;
            if (t_max >= 1) {
                __cpuid_count(0x14, 1, a, b, c, d);
                t_eax1 = a;
                t_ebx1 = b;
            }

            if (k == 0) {
                max_sl = t_max; ebx0 = t_ebx; ecx0 = t_ecx;
                eax1 = t_eax1; ebx1 = t_ebx1;
            } else if (t_max != max_sl || t_ebx != ebx0 || t_ecx != ecx0 ||
                       t_eax1 != eax1 || t_ebx1 != ebx1) {
                std::fprintf(stderr,
                    "[warn] cpu %d: 同一核重复读取结果不稳定（%#x/%#x/%#x vs %#x/%#x/%#x）\n",
                    cpu, max_sl, ebx0, ecx0, t_max, t_ebx, t_ecx);
            }
        }
        s.max_sl = max_sl;
        s.ebx0   = ebx0;
        s.ecx0   = ecx0;
        s.eax1   = eax1;
        s.ebx1   = ebx1;
    }
    return true;
}

// ── 把一条 sample 摊平成「可比较的具名字段」清单 ──────────────────────────
std::vector<named_field> fields_of(const sample &s)
{
    std::vector<named_field> f;
    f.push_back({"CPUID.07H.00H:EBX[25] PT 存在", s.pt_supported ? 1u : 0u});
    f.push_back({"CPUID.14H.00H:EAX 最大子叶", s.max_sl});

    for (const auto &bn : k_ebx0_bits)
        f.push_back({std::string("14H.00H:EBX[") + std::to_string(bn.bit) + "] " + bn.name,
                     (s.ebx0 >> bn.bit) & 1u});

    for (const auto &bn : k_ecx0_bits)
        f.push_back({std::string("14H.00H:ECX[") + std::to_string(bn.bit) + "] " + bn.name,
                     (s.ecx0 >> bn.bit) & 1u});

    f.push_back({"14H.01H:EAX[2:0] RANGECNT（IP 过滤/TraceStop 范围数）", s.eax1 & 0x7u});
    f.push_back({"14H.01H:EAX[31:16] MTCFreq 编码位图", (s.eax1 >> 16) & 0xFFFFu});
    f.push_back({"14H.01H:EBX[15:0] CycThresh 编码位图", s.ebx1 & 0xFFFFu});
    f.push_back({"14H.01H:EBX[31:16] PSBFreq 编码位图", (s.ebx1 >> 16) & 0xFFFFu});
    return f;
}

std::string fmt_cpu_list(const std::vector<int> &v)
{
    if (v.empty()) return "-";
    std::string out;
    size_t i = 0;
    while (i < v.size()) {
        size_t j = i;
        while (j + 1 < v.size() && v[j + 1] == v[j] + 1) ++j;
        if (!out.empty()) out += ",";
        if (j > i) out += std::to_string(v[i]) + "-" + std::to_string(v[j]);
        else       out += std::to_string(v[i]);
        i = j + 1;
    }
    return out;
}

const char *core_label(uint32_t ct)
{
    switch (ct) {
        case 0x20: return "E";   // Intel Atom
        case 0x40: return "P";   // Intel Core
        case 0x00: return "-";   // 叶 1AH 不存在
        default:   return "?";
    }
}

void print_bitmap(const char *label, uint32_t bitmap)
{
    std::printf("   %-42s :", label);
    bool any = false;
    for (int i = 0; i < 16; ++i) {
        if (bitmap & (1u << i)) {
            std::printf(" %d", i);
            any = true;
        }
    }
    if (!any) std::printf(" (空)");
    std::printf("   [raw 0x%04x]\n", bitmap);
}

void print_decoded(const sample &s, const char *indent)
{
    std::printf("%s14H.00H:EAX = 0x%08x (max_sl=%u)\n", indent, s.max_sl, s.max_sl);
    std::printf("%s14H.00H:EBX = 0x%08x\n", indent, s.ebx0);
    for (const auto &bn : k_ebx0_bits)
        std::printf("%s   [%2u] %-58s = %u\n", indent, bn.bit, bn.name,
                    (s.ebx0 >> bn.bit) & 1u);
    std::printf("%s14H.00H:ECX = 0x%08x\n", indent, s.ecx0);
    for (const auto &bn : k_ecx0_bits)
        std::printf("%s   [%2u] %-58s = %u\n", indent, bn.bit, bn.name,
                    (s.ecx0 >> bn.bit) & 1u);
    std::printf("%s14H.01H:EAX = 0x%08x   RANGECNT=%u\n", indent, s.eax1, s.eax1 & 0x7u);
    std::printf("%s14H.01H:EBX = 0x%08x\n", indent, s.ebx1);
    print_bitmap("MTCFreq 可用编码 (bitmap>>16)", (s.eax1 >> 16) & 0xFFFFu);
    print_bitmap("CycThresh 可用编码", s.ebx1 & 0xFFFFu);
    print_bitmap("PSBFreq 可用编码 (bitmap>>16)", (s.ebx1 >> 16) & 0xFFFFu);
}

void usage(const char *argv0)
{
    std::printf(
        "用法: %s [选项]\n"
        "  --cpu N        只测一个逻辑处理器（默认：全部在线核）\n"
        "  --cpus LIST    只测指定核，如 0,12-21\n"
        "  --repeat N     每核重复 cpuid 次数，用于发现读数不稳（默认 3）\n"
        "  --verbose      额外打印每个核的完整解码\n"
        "  退出码：0 = 全核能力一致；1 = 不一致；2 = 用法/环境错误\n",
        argv0);
}

std::vector<int> parse_cpu_list(const char *s)
{
    std::vector<int> out;
    const char *p = s;
    while (*p) {
        char *end = nullptr;
        long lo = std::strtol(p, &end, 10);
        if (end == p) break;
        p = end;
        long hi = lo;
        if (*p == '-') {
            ++p;
            hi = std::strtol(p, &end, 10);
            p = end;
        }
        for (long c = lo; c <= hi; ++c) out.push_back(static_cast<int>(c));
        if (*p == ',') ++p;
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::vector<int> online_cpus()
{
    FILE *f = std::fopen("/sys/devices/system/cpu/online", "r");
    if (f) {
        char buf[4096] = {0};
        if (std::fgets(buf, sizeof(buf), f)) {
            std::fclose(f);
            char *nl = std::strchr(buf, '\n');
            if (nl) *nl = '\0';
            return parse_cpu_list(buf);
        }
        std::fclose(f);
    }
    const long n = sysconf(_SC_NPROCESSORS_CONF);
    std::vector<int> all;
    for (long i = 0; i < n; ++i) all.push_back(static_cast<int>(i));
    return all;
}

} // namespace

int main(int argc, char **argv)
{
    std::vector<int> only;
    bool have_filter = false;
    bool verbose     = false;
    int  repeat      = 3;

    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--help") || !std::strcmp(argv[i], "-h")) {
            usage(argv[0]);
            return 2;
        } else if (!std::strcmp(argv[i], "--verbose")) {
            verbose = true;
        } else if (!std::strcmp(argv[i], "--cpu") && i + 1 < argc) {
            only.push_back(std::atoi(argv[++i]));
            have_filter = true;
        } else if (!std::strcmp(argv[i], "--cpus") && i + 1 < argc) {
            only = parse_cpu_list(argv[++i]);
            have_filter = true;
        } else if (!std::strcmp(argv[i], "--repeat") && i + 1 < argc) {
            repeat = std::max(1, std::atoi(argv[++i]));
        } else {
            std::fprintf(stderr, "未知参数: %s\n", argv[i]);
            usage(argv[0]);
            return 2;
        }
    }

    const std::vector<int> cpus = have_filter ? only : online_cpus();
    if (cpus.empty()) {
        std::fprintf(stderr, "没有可测的 CPU\n");
        return 2;
    }

    std::vector<sample> rows;
    rows.reserve(cpus.size());
    for (int c : cpus) {
        sample s;
        if (read_one(c, s, repeat)) rows.push_back(s);
    }
    if (rows.empty()) {
        std::fprintf(stderr, "所有 CPU 都读取失败\n");
        return 2;
    }

    // ── 1. 原始值一览 ────────────────────────────────────────────────────
    std::printf("\n== 逐核原始值（全部来自 CPUID，未触碰 MSR）==\n");
    std::printf("cpu  apic  core  fms        PT  14H.EAX   14H.EBX     14H.ECX      "
                "14H.01H.EAX  14H.01H.EBX\n");
    for (const auto &s : rows) {
        std::printf("%3d %5u  %-4s  %-9s  %u   %#8x  %#08x  %#08x  %#010x   %#08x\n",
                    s.cpu, s.apic_id, core_label(s.core_type),
                    (std::to_string((s.fms >> 8) & 0xF) + "/" +
                     std::to_string(((s.fms >> 4) & 0xF) | (((s.fms >> 16) & 0xF) << 4)) + "/" +
                     std::to_string(s.fms & 0xF)).c_str(),
                    s.pt_supported ? 1u : 0u,
                    s.max_sl, s.ebx0, s.ecx0, s.eax1, s.ebx1);
    }

    // ── 2. 按能力分组（身份字段不参与分组）────────────────────────────────
    std::map<std::string, std::vector<int>> groups;
    for (const auto &s : rows) {
        std::string key;
        for (const auto &f : fields_of(s))
            key += std::to_string(f.value) + "/";
        groups[key].push_back(s.cpu);
    }

    std::printf("\n== 能力分组（按 CPUID 能力字段去重，共 %zu 组）==\n", groups.size());
    int gi = 0;
    for (const auto &kv : groups) {
        int idx = -1;
        for (size_t i = 0; i < rows.size(); ++i)
            if (rows[i].cpu == kv.second[0]) { idx = static_cast<int>(i); break; }
        std::printf("\n--- 组 %c: cpu %s （%zu 个）---\n", 'A' + gi,
                    fmt_cpu_list(kv.second).c_str(), kv.second.size());
        if (idx >= 0) print_decoded(rows[idx], "   ");
        ++gi;
    }

    // ── 3. 差异清单 ──────────────────────────────────────────────────────
    std::printf("\n== 逐字段差异（只列不一致的）==\n");
    bool any_diff = false;
    const auto base_fields = fields_of(rows[0]);
    for (size_t k = 0; k < base_fields.size(); ++k) {
        std::map<uint32_t, std::vector<int>> by_value;
        for (const auto &s : rows) by_value[fields_of(s)[k].value].push_back(s.cpu);
        if (by_value.size() <= 1) continue;

        any_diff = true;
        std::printf(" [!] %s\n", base_fields[k].name.c_str());
        for (const auto &vv : by_value)
            std::printf("       = 0x%x  <- cpu %s\n", vv.first,
                        fmt_cpu_list(vv.second).c_str());
    }
    if (!any_diff) std::printf("  （无差异：所有核的 PT 能力完全一致）\n");

    // ── 4. 全核交集：一套配置能不能同时开满 ───────────────────────────────
    uint32_t and_ebx0 = 0xFFFFFFFFu, and_ecx0 = 0xFFFFFFFFu;
    uint32_t and_eax1 = 0xFFFFFFFFu, and_ebx1 = 0xFFFFFFFFu;
    uint32_t min_range = 0xFF;
    bool     all_pt    = true;
    for (const auto &s : rows) {
        all_pt    = all_pt && s.pt_supported && s.leaf14;
        and_ebx0 &= s.ebx0;
        and_ecx0 &= s.ecx0;
        and_eax1 &= s.eax1;
        and_ebx1 &= s.ebx1;
        min_range = std::min(min_range, s.eax1 & 0x7u);
    }

    std::printf("\n== 全核公共可用集合（逐位 AND）==\n");
    std::printf("   PT 在每一核上都可用            : %s\n", all_pt ? "是" : "否");
    std::printf("   EBX 位与 = 0x%08x\n", and_ebx0);
    for (const auto &bn : k_ebx0_bits)
        std::printf("      [%2u] %-58s = %u\n", bn.bit, bn.name, (and_ebx0 >> bn.bit) & 1u);
    std::printf("   ECX 位与 = 0x%08x\n", and_ecx0);
    for (const auto &bn : k_ecx0_bits)
        std::printf("      [%2u] %-58s = %u\n", bn.bit, bn.name, (and_ecx0 >> bn.bit) & 1u);
    std::printf("   RANGECNT 最小值                : %u\n", min_range);
    print_bitmap("   全核都支持的 MTCFreq 编码", (and_eax1 >> 16) & 0xFFFFu);
    print_bitmap("   全核都支持的 CycThresh 编码", and_ebx1 & 0xFFFFu);
    print_bitmap("   全核都支持的 PSBFreq 编码", (and_ebx1 >> 16) & 0xFFFFu);

    // ── 5. 结论 ──────────────────────────────────────────────────────────
    std::printf("\n== 结论 ==\n");
    if (!any_diff) {
        std::printf("   全核 PT 能力一致：一套 MSR 配置可以无差别套用到全部 %zu 个逻辑处理器。\n",
                    rows.size());
    } else {
        std::printf("   存在 %zu 种能力组合。按核类型分别配置，或只用上表「公共可用集合」。\n",
                    groups.size());
        std::printf("   注意 §36.3.1.1：ECX[31] 决定 IP payload 是 RIP 还是 LIP，\n"
                    "   也决定 IP 过滤/TraceStop 的地址比较基准 —— 混用时同一份 ADDRn 值\n"
                    "   在不同核上语义不同。\n");
    }

    if (verbose) {
        std::printf("\n== 逐核完整解码 ==\n");
        for (const auto &s : rows) {
            std::printf("\ncpu %d (apic %u, core %s, native_model 0x%x, fms 0x%x)\n",
                        s.cpu, s.apic_id, core_label(s.core_type), s.native_model, s.fms);
            print_decoded(s, "   ");
        }
    }

    return any_diff ? 1 : 0;
}
