/**
 * bsp_identity.cpp — init.elf 的 BSP 身份（CPUID 事实）
 *
 * 定位
 * ----
 *   在启动横幅之后、Phase 0 其余动作之前调用一次，把「这次是哪颗核在跑」
 *   写进串口与 ring_log（→ 落盘 init_log_<salt>.txt）。它不参与任何判定，
 *   只提供跨启动比对时的第一列：核身份。
 *
 * 为什么本地落一份 cpuid 封装，而不是用 arch/x86_64/cpuid_intel.h
 * --------------------------------------------------------------
 *   那份头只给声明，实现落在 kernel.elf 的汇编侧（cpuid_intel.asm），
 *   init.elf 的链接集里没有它。init_time.cpp 已经出于同一原因自带了一个
 *   局部 cpuid_leaf()；这里与它同规——不在 init 世界新开一套全局 cpuid
 *   设施，也不为了一个四行封装去改 kernel 的链接集。
 *
 * 混合核类型的判据（Intel）
 * ------------------------
 *   CPUID.07H:0:EDX[15]  = Hybrid（有异构核）
 *   CPUID.1AH:EAX[31:24] = Core Type：0x40 = Core（P 核）/ 0x20 = Atom（E 核）
 *   未开 Hybrid 时 1AH 无意义，一律打 `core_type=-`，绝不猜。
 *   其它取值原样打印并标 `?`：宁可让读的人看到陌生编码，也不套一个可能错的标签。
 */
#include "init/util/bsp_identity.h"

#include "init/util/printk.h"

namespace {

// ── CPUID 最小封装（与 init_time.cpp 的局部封装同规，见文件头）──
void cpuid_leaf(uint32_t leaf, uint32_t sub,
                uint32_t* a, uint32_t* b, uint32_t* c, uint32_t* d)
{
    asm volatile("cpuid"
                 : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
                 : "a"(leaf), "c"(sub));
}

uint32_t max_basic_leaf()
{
    uint32_t a, b, c, d;
    cpuid_leaf(0, 0, &a, &b, &c, &d);
    return a;
}

uint32_t max_ext_leaf()
{
    uint32_t a, b, c, d;
    cpuid_leaf(0x80000000u, 0, &a, &b, &c, &d);
    return a;
}

// leaf 0 的 EBX/EDX/ECX 依次是厂商串的三个双字（Intel 惯例是 "GenuineIntel"）。
void read_vendor(char out[13])
{
    uint32_t a, b, c, d;
    cpuid_leaf(0, 0, &a, &b, &c, &d);
    const uint32_t w[3] = { b, d, c };
    for (uint32_t i = 0; i < 12; ++i)
        out[i] = (char)((w[i / 4] >> ((i % 4) * 8)) & 0xFFu);
    out[12] = '\0';
}

// brand 串 = 0x80000002..0x80000004 共 48 字节，Intel 惯例**左**补空格，
// 所以要两头都剪（只剪尾会打出 20 个前导空格）。没有 brand 的 CPU 打空串。
void read_brand(char* out, uint32_t cap)
{
    out[0] = '\0';
    if (max_ext_leaf() < 0x80000004u) return;

    char raw[49];
    for (uint32_t i = 0; i < 3; ++i) {
        uint32_t a, b, c, d;
        cpuid_leaf(0x80000002u + i, 0, &a, &b, &c, &d);
        const uint32_t w[4] = { a, b, c, d };
        for (uint32_t k = 0; k < 4; ++k)
            for (uint32_t j = 0; j < 4; ++j)
                raw[i * 16 + k * 4 + j] = (char)((w[k] >> (j * 8)) & 0xFFu);
    }
    raw[48] = '\0';

    uint32_t lo = 0;
    while (lo < 48 && (raw[lo] == ' ' || raw[lo] == '\0')) ++lo;
    uint32_t hi = 48;
    while (hi > lo && (raw[hi - 1] == ' ' || raw[hi - 1] == '\0')) --hi;

    uint32_t n = 0;
    for (uint32_t i = lo; i < hi && n + 1 < cap; ++i) out[n++] = raw[i];
    out[n] = '\0';
}

struct signature_t {
    uint32_t family;
    uint32_t model;
    uint32_t stepping;
};

// Intel SDM 的编码：family 0xF 时真实 family = base + ext；
// family 6 (Intel 主流) 与 0xF 时真实 model = base_model + (ext_model << 4)。
signature_t decode_signature(uint32_t eax)
{
    const uint32_t base_family = (eax >> 8) & 0xFu;
    const uint32_t base_model  = (eax >> 4) & 0xFu;
    const uint32_t ext_model   = (eax >> 16) & 0xFu;
    const uint32_t ext_family  = (eax >> 20) & 0xFFu;

    signature_t s{};
    s.family   = (base_family == 0xFu) ? (base_family + ext_family) : base_family;
    s.model    = (base_family == 0x6u || base_family == 0xFu)
                     ? (base_model + (ext_model << 4))
                     : base_model;
    s.stepping = eax & 0xFu;
    return s;
}

// x2APIC ID 的取法按可信度排序：1FH(V2 拓扑) → 0BH(拓扑) → 01H 的 8 位初值。
// 前两者「支持」的判据是 EBX[15:0] != 0（该 leaf 有效时每级都要报逻辑核数）；
// 都不可用才退回 1H，并如实报告 x2apic=0。
uint32_t read_apic_id(bool* x2apic)
{
    const uint32_t max_leaf = max_basic_leaf();
    uint32_t a, b, c, d;

    if (max_leaf >= 0x1Fu) {
        cpuid_leaf(0x1Fu, 0, &a, &b, &c, &d);
        if ((b & 0xFFFFu) != 0) { *x2apic = true; return d; }
    }
    if (max_leaf >= 0x0Bu) {
        cpuid_leaf(0x0Bu, 0, &a, &b, &c, &d);
        if ((b & 0xFFFFu) != 0) { *x2apic = true; return d; }
    }
    cpuid_leaf(1, 0, &a, &b, &c, &d);
    *x2apic = false;
    return (b >> 24) & 0xFFu;
}

bool hybrid_supported(uint32_t max_leaf)
{
    if (max_leaf < 7u) return false;
    uint32_t a, b, c, d;
    cpuid_leaf(7, 0, &a, &b, &c, &d);
    return (d & (1u << 15)) != 0;
}

const char* core_type_name(uint32_t t)
{
    switch (t) {
    case 0x40u: return "P-core";
    case 0x20u: return "E-core";
    default:    return "unknown";
    }
}

// 有界拷贝（含 NUL）：拼接标识文本走它，坏数据不能借 %s 越界。
uint32_t copy_z(char* dst, uint32_t cap, const char* s)
{
    uint32_t n = 0;
    if (cap == 0) return 0;
    while (n + 1 < cap && s[n] != '\0') { dst[n] = s[n]; ++n; }
    dst[n] = '\0';
    return n;
}

// TSC 名义频率（CPUID.15H：freq = ECX * EBX / EAX）。
// 只报**名义值**，不做校准：校准是 init_time 的活（它会退回 HPET 实测），
// 这里要的是"日志第一屏就能看到换算常量"，而不是第二套时基。
// 拿不到（15H 全 0 / 比值超出合理区间）返回 0，打 `tsc=?`，不猜。
uint64_t tsc_hz_nominal()
{
    if (max_basic_leaf() < 0x15u) return 0;
    uint32_t a, b, c, d;
    cpuid_leaf(0x15u, 0, &a, &b, &c, &d);
    if (a == 0 || b == 0 || c == 0) return 0;
    const uint64_t hz = (uint64_t)c * (uint64_t)b / (uint64_t)a;
    if (hz < 100000000ull || hz > 100000000000ull) return 0;
    return hz;
}

}  // namespace

uint64_t bsp_l3_bytes()
{
    if (max_basic_leaf() < 4u) return 0;

    for (uint32_t i = 0; i < 16; ++i) {
        uint32_t a, b, c, d;
        cpuid_leaf(4, i, &a, &b, &c, &d);
        const uint32_t type = a & 0x1Fu;
        if (type == 0) break;                       // 缓存链表终止
        const uint32_t level = (a >> 5) & 0x7u;
        if (level != 3u) continue;

        // EBX：line=(bits 11:0)+1，partitions=(bits 21:12)+1，ways=(bits 31:22)+1
        const uint64_t line  = (uint64_t)(b & 0xFFFu) + 1;
        const uint64_t parts = (uint64_t)((b >> 12) & 0x3FFu) + 1;
        const uint64_t ways  = (uint64_t)((b >> 22) & 0x3FFu) + 1;
        const uint64_t sets  = (uint64_t)c + 1;
        return line * parts * ways * sets;
    }
    return 0;
}

void bsp_identity_report(uint32_t logical_processor_count)
{
    const uint32_t max_leaf = max_basic_leaf();
    const uint32_t max_ext  = max_ext_leaf();

    char vendor[13];
    char brand[49];
    read_vendor(vendor);
    read_brand(brand, sizeof(brand));

    init_printk("bsp: vendor=\"%s\" brand=\"%s\"", vendor, brand);

    uint32_t a, b, c, d;
    cpuid_leaf(1, 0, &a, &b, &c, &d);
    const signature_t sig = decode_signature(a);

    const uint64_t l3 = bsp_l3_bytes();
    // TSC 名义频率：日志里所有测量都同时留原始 tick，宿主侧用它做换算重演。
    const uint64_t tsc_hz = tsc_hz_nominal();
    // 两个数都按「未知打 ?，绝不猜」的口径拼成文本，避免 4 种组合四条格式串。
    char l3_text[24];
    char tsc_text[24];
    {
        // 小工具：u64 → 十进制（带可选小数位），无浮点。
        auto put_u64 = [](char* out, uint32_t cap, uint64_t v) {
            char t[24];
            int k = 0;
            if (v == 0) t[k++] = '0';
            while (v != 0) { t[k++] = (char)('0' + (int)(v % 10ull)); v /= 10ull; }
            uint32_t n = 0;
            while (k > 0 && n + 1 < cap) out[n++] = t[--k];
            out[n] = '\0';
            return n;
        };

        if (l3 == 0) {
            copy_z(l3_text, sizeof(l3_text), "?");
        } else {
            const uint32_t n = put_u64(l3_text, sizeof(l3_text), l3 / 1024);
            copy_z(l3_text + n, (uint32_t)sizeof(l3_text) - n, "KB");
        }

        if (tsc_hz == 0) {
            copy_z(tsc_text, sizeof(tsc_text), "?");
        } else {
            // MHz 保留一位小数：2995.2MHz（比整数 MHz 多一位，够回算用）
            uint32_t n = put_u64(tsc_text, sizeof(tsc_text), tsc_hz / 1000000ull);
            tsc_text[n++] = '.';
            tsc_text[n++] = (char)('0' + (int)((tsc_hz / 100000ull) % 10ull));
            copy_z(tsc_text + n, (uint32_t)sizeof(tsc_text) - n, "MHz");
        }
    }

    init_printk("bsp: family=%lu model=0x%lx(%lu) stepping=%lu "
                "max_leaf=0x%lx max_ext=0x%lx l3=%s tsc=%s",
                (unsigned long)sig.family, (unsigned long)sig.model,
                (unsigned long)sig.model, (unsigned long)sig.stepping,
                (unsigned long)max_leaf, (unsigned long)max_ext,
                l3_text, tsc_text);

    bool x2apic = false;
    const uint32_t apic = read_apic_id(&x2apic);

    const bool hybrid = hybrid_supported(max_leaf);
    uint32_t core_type = 0;
    if (hybrid && max_leaf >= 0x1Au) {
        cpuid_leaf(0x1Au, 0, &a, &b, &c, &d);
        core_type = (a >> 24) & 0xFFu;
    }

    // core_type 文本：非混合核打 `-`（1AH 无意义，套 P-core 标签等于编造依据）；
    // 混合核打 `0x40(P-core)`，未知编码照样原样给出 `0x??(unknown)`。
    char type_text[40];
    {
        uint32_t n = 0;
        auto put = [&](char ch) { if (n + 1 < sizeof(type_text)) type_text[n++] = ch; };
        if (!hybrid) {
            put('-');
        } else {
            static const char hx[] = "0123456789abcdef";
            put('0'); put('x');
            put(hx[(core_type >> 4) & 0xFu]); put(hx[core_type & 0xFu]);
            put('(');
            for (const char* p = core_type_name(core_type); *p != '\0'; ++p) put(*p);
            put(')');
        }
        type_text[n] = '\0';
    }

    // 逻辑核数：0 = 固件没报，打 `?` 而不是打 0（0 会让读的人以为是坏数据）。
    char cpus_text[24];
    {
        uint32_t n = 0;
        if (logical_processor_count == 0) {
            cpus_text[n++] = '?';
        } else {
            char t[16];
            int k = 0;
            uint32_t v = logical_processor_count;
            while (v != 0) { t[k++] = (char)('0' + (int)(v % 10u)); v /= 10u; }
            while (k > 0) cpus_text[n++] = t[--k];
        }
        cpus_text[n] = '\0';
    }

    init_printk("bsp: apic=0x%lx x2apic=%lu hybrid=%lu core_type=%s cpus=%s",
                (unsigned long)apic, (unsigned long)(x2apic ? 1u : 0u),
                (unsigned long)(hybrid ? 1u : 0u), type_text, cpus_text);

    // ── FPU/SSE 状态自证 ──
    //   init 的 C++ 侧从 2026-10-31 起允许 xmm（一次性 BSP，无上下文切换），
    //   于是"FPU 真的可用"变成一条前提。这条前提若被固件换版打破，init 会
    //   在第一条 SSE 指令上静默死掉（#NM/#UD → 异常链），排查看不到任何线索。
    //   所以把 CR0/CR4 的几个关键位打进第一屏：ts/em 应为 0，osfxsr/osxmexcpt 应为 1。
    //
    //   avx 一项曾误读 CR4 bit27（那是 OSXSAVE 之外的保留位，CR4 根本没有 AVX 位）。
    //   「AVX 是否可用」的判据是 XCR0 的 bit2（YMM 状态被使能），前提是
    //   CR4.OSXSAVE=1 且执行 XGETBV 合法；OSXSAVE=0 时打 0 而不是猜。
    {
        uint64_t cr0 = 0, cr4 = 0;
        asm volatile("mov %%cr0, %0" : "=r"(cr0));
        asm volatile("mov %%cr4, %0" : "=r"(cr4));
        const uint64_t osxsave = (cr4 >> 18) & 1u;
        uint64_t avx = 0;
        if (osxsave) {
            uint32_t xcr0_lo = 0, xcr0_hi = 0;
            asm volatile("xgetbv" : "=a"(xcr0_lo), "=d"(xcr0_hi) : "c"(0));
            avx = ((uint64_t)xcr0_hi << 32 | xcr0_lo) >> 2 & 1u;
        }
        init_printk("bsp: fpu cr0.ts=%lu cr0.em=%lu cr4.osfxsr=%lu cr4.osxmexcpt=%lu "
                    "cr4.osxsave=%lu avx=%lu",
                    (unsigned long)((cr0 >> 3) & 1u), (unsigned long)((cr0 >> 2) & 1u),
                    (unsigned long)((cr4 >> 9) & 1u), (unsigned long)((cr4 >> 10) & 1u),
                    (unsigned long)osxsave, (unsigned long)avx);
    }
}
