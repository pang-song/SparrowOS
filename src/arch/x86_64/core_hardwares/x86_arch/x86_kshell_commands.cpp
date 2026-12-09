/**
 * @file x86_kshell_commands.cpp
 * @brief kshell x86 架构诊断命令
 *
 * 所有命令 SAFE 等级，直接执行无确认。
 * 零 libc/libc++ 依赖。
 *
 * @note 数值 token 的解析由 parse_line 在分词阶段自动完成，
 *       结果存储在 token.num_value 中。命令处理器通过
 *       token_to_uint64() 直接读取，无需手写解析器。
 *
 * @note kshell_v2 适配：命令输出改走 exec_log_slice（每条命令一片），
 *       级别用 klog::level_t，不再用旧 kout 流式拼接。
 */
#include "shell/kshell_v2.h"
#include "log/exec_log_slice.h"
#include "util/OS_utils.h"
#include "arch/x86_64/cpuid_intel.h"
#include "arch/x86_64/core_hardwares/HPET.h"
#include "arch/x86_64/core_hardwares/fpu_xstate.h"     // g_fpu：模板 + 每核 XCR0 快照
#include "arch/x86_64/core_hardwares/lapic.h"
#include "arch/x86_64/port_io.h"
#include "ktime.h"                                    // GetTime_in_os / get_microsecond_stamp
#include "arch/x86_64/core_hardwares/rtc.h"           // macro_tm_to_epoch_sec

// ── 旧 util/kshell.h 的定位常量 ──────────────────────────────────
// kshell_v2 不再经由该头提供这些常量；按值就地复刻，保持 KURD 的
// in_module_location / event_code 语义不变（值与新框架内部一致）。
namespace INFR_LOCATIONS{
    constexpr uint8_t KSHELL = 0x01;
    namespace KSHELL_EVENTS{
        namespace COMMON_FAIL_REASONS{
            constexpr uint16_t SHELL_NOT_INITIALIZED = 0x0001;
            constexpr uint16_t INVALID_PARAMETER = 0x0002;
            constexpr uint16_t NOT_FOUND = 0x0003;
        };
        constexpr uint8_t COMMAND_INIT = 0x0;
        constexpr uint8_t COMMAND_REGISTER = 0x01;
        namespace COMMAND_REGISTER_RESULTS{
            namespace FAIL_REASONS{
                constexpr uint16_t INSERT_RBTREE_FAIL = 0x0004;
            }
        }
        constexpr uint8_t COMMAND_UNREGISTER = 0x02;
        constexpr uint8_t COMMAND_EXECUTE = 0x03;
        constexpr uint8_t COMMAND_FIND = 0x04;
        constexpr uint8_t COMMAND_PARSE = 0x05;
        constexpr uint8_t COMMAND_HELP = 0x06;
        constexpr uint8_t SHELL_LOOP = 0x07;
    }
};

using namespace INFR_LOCATIONS::KSHELL_EVENTS::COMMON_FAIL_REASONS;

static KURD_t make_ok() {
    return {result_code::SUCCESS, 0, module_code::INFRA,
            INFR_LOCATIONS::KSHELL, 0, level_code::INFO, err_domain::CORE_MODULE};
}

static bool tok_eq(const token_t& t, const char* s) {
    size_t n = strlen_in_kernel(s);
    return (t.len == n) && (strcmp_in_kernel(t.str, s, n) == 0);
}

// ── 输出拼接辅助（用于“单条逻辑行由多段拼成”的场合，如特性列表/端口扫描）──
static void buf_append(char* buf, size_t cap, size_t& len, const char* s) {
    while (*s && len + 1 < cap) buf[len++] = *s++;
    buf[len] = '\0';
}
static void buf_append_num(char* buf, size_t cap, size_t& len,
                           uint64_t v, numer_system_select radix) {
    char tmp[72];
    uint64_t n = format_num_to_buffer(tmp, v, num_format_t::u64, radix);
    for (uint64_t i = 0; i < n && len + 1 < cap; ++i) buf[len++] = tmp[i];
    buf[len] = '\0';
}

// ── cpuid ─────────────────────────────────────────────────────

KURD_t cmd_cpuid(const line_t* line, exec_log_slice& out) {
    KURD_t ok = make_ok();
    ok.event_code = INFR_LOCATIONS::KSHELL_EVENTS::COMMAND_EXECUTE;

    if (line->token_count < 2) {
        out.print(klog::level::ERROR, "[ERROR] Usage: cpuid <leaf> [subleaf]\n");
        return ok;
    }

    uint64_t leaf;
    if (!token_to_uint64(line->tokens[1], &leaf)) {
        out.print(klog::level::ERROR, "[ERROR] invalid leaf\n"); return ok;
    }

    uint64_t sub = 0;
    if (line->token_count >= 3) {
        if (!token_to_uint64(line->tokens[2], &sub)) {
            out.print(klog::level::ERROR, "[ERROR] invalid subleaf\n"); return ok;
        }
    }

    cpuid_tmp cp((uint32_t)leaf, (uint32_t)sub);

    out.print(klog::level::INFO, "CPUID leaf=0x%llx subleaf=%llu\n",
              (unsigned long long)leaf, (unsigned long long)sub);
    out.print(klog::level::INFO, "  eax=0x%llx  ebx=0x%llx  ecx=0x%llx  edx=0x%llx\n",
              (unsigned long long)cp.eax, (unsigned long long)cp.ebx,
              (unsigned long long)cp.ecx, (unsigned long long)cp.edx);

    // Parse known leaves
    if (leaf == 0) {
        char vendor[13];
        vendor[0] = (cp.ebx >> 0) & 0xFF; vendor[1] = (cp.ebx >> 8) & 0xFF;
        vendor[2] = (cp.ebx >> 16) & 0xFF; vendor[3] = (cp.ebx >> 24) & 0xFF;
        vendor[4] = (cp.edx >> 0) & 0xFF; vendor[5] = (cp.edx >> 8) & 0xFF;
        vendor[6] = (cp.edx >> 16) & 0xFF; vendor[7] = (cp.edx >> 24) & 0xFF;
        vendor[8] = (cp.ecx >> 0) & 0xFF; vendor[9] = (cp.ecx >> 8) & 0xFF;
        vendor[10] = (cp.ecx >> 16) & 0xFF; vendor[11] = (cp.ecx >> 24) & 0xFF;
        vendor[12] = 0;
        out.print(klog::level::INFO, "  Vendor: %s\n", vendor);
    }
    if (leaf == 1) {
        out.print(klog::level::INFO,
                  "  Stepping=%llu Model=%llu Family=%llu ExtModel=%llu ExtFamily=%llu\n",
                  (unsigned long long)(cp.eax & 0xF),
                  (unsigned long long)((cp.eax >> 4) & 0xF),
                  (unsigned long long)((cp.eax >> 8) & 0xF),
                  (unsigned long long)((cp.eax >> 16) & 0xF),
                  (unsigned long long)((cp.eax >> 20) & 0xFF));
    }
    if (leaf >= 0x80000002 && leaf <= 0x80000004) {
        static char brand[49];
        uint32_t* bp = (uint32_t*)brand + ((leaf - 0x80000002) * 4);
        bp[0] = cp.eax; bp[1] = cp.ebx; bp[2] = cp.ecx; bp[3] = cp.edx;
        if (leaf == 0x80000004) {
            brand[48] = 0;
            out.print(klog::level::INFO, "  Brand: %s\n", brand);
        }
    }

    return ok;
}

// ── cpuinfo ────────────────────────────────────────────────────

KURD_t cmd_cpuinfo(const line_t* line, exec_log_slice& out) {
    (void)line;
    KURD_t ok = make_ok();
    ok.event_code = INFR_LOCATIONS::KSHELL_EVENTS::COMMAND_EXECUTE;

    cpuid_tmp cp0(0, 0);
    cpuid_tmp cp1(1, 0);
    cpuid_tmp cp7(7, 0);
    cpuid_tmp cpext(0x80000000, 0);

    out.print(klog::level::INFO, "=== CPU Info ===\n");

    // Vendor
    char vendor[13];
    vendor[0]  = (cp0.ebx >> 0) & 0xFF; vendor[1]  = (cp0.ebx >> 8) & 0xFF;
    vendor[2]  = (cp0.ebx >> 16) & 0xFF; vendor[3] = (cp0.ebx >> 24) & 0xFF;
    vendor[4]  = (cp0.edx >> 0) & 0xFF; vendor[5]  = (cp0.edx >> 8) & 0xFF;
    vendor[6]  = (cp0.edx >> 16) & 0xFF; vendor[7] = (cp0.edx >> 24) & 0xFF;
    vendor[8]  = (cp0.ecx >> 0) & 0xFF; vendor[9]  = (cp0.ecx >> 8) & 0xFF;
    vendor[10] = (cp0.ecx >> 16) & 0xFF; vendor[11]= (cp0.ecx >> 24) & 0xFF;
    vendor[12] = 0;
    out.print(klog::level::INFO, "  Vendor: %s\n", vendor);

    // Brand string
    if (cpext.eax >= 0x80000004) {
        char brand[49];
        for (uint32_t l = 0x80000002; l <= 0x80000004; l++) {
            cpuid_tmp cpb(l, 0);
            uint32_t* bp = (uint32_t*)brand + ((l - 0x80000002) * 4);
            bp[0] = cpb.eax; bp[1] = cpb.ebx; bp[2] = cpb.ecx; bp[3] = cpb.edx;
        }
        brand[48] = 0;
        out.print(klog::level::INFO, "  Brand: %s\n", brand);
    }

    // CPUID leaf 1 details
    uint8_t stepping = cp1.eax & 0xF;
    uint8_t model    = (cp1.eax >> 4) & 0xF;
    uint8_t family   = (cp1.eax >> 8) & 0xF;
    uint8_t ext_model= (cp1.eax >> 16) & 0xF;
    uint8_t ext_family = (cp1.eax >> 20) & 0xFF;
    if (family == 15) family += ext_family;
    if (family == 15 || family == 6) model = (ext_model << 4) | model;

    out.print(klog::level::INFO, "  Family: %llu  Model: %llu  Stepping: %llu\n",
              (unsigned long long)family, (unsigned long long)model,
              (unsigned long long)stepping);

    // Topology
    uint8_t core_count = (uint8_t)((cp1.ebx >> 16) & 0xFF);
    out.print(klog::level::INFO, "  Logical CPUs: %llu\n", (unsigned long long)core_count);

    // Feature flags (basics)
    char feat[256]; size_t fl = 0; feat[0] = '\0';
    buf_append(feat, sizeof(feat), fl, "  Features:");
    if (cp1.edx & (1 << 4))  buf_append(feat, sizeof(feat), fl, " TSC");
    if (cp1.edx & (1 << 15)) buf_append(feat, sizeof(feat), fl, " CMOV");
    if (cp1.edx & (1 << 23)) buf_append(feat, sizeof(feat), fl, " MMX");
    if (cp1.edx & (1 << 25)) buf_append(feat, sizeof(feat), fl, " SSE");
    if (cp1.edx & (1 << 26)) buf_append(feat, sizeof(feat), fl, " SSE2");
    if (cp1.ecx & (1 << 0))  buf_append(feat, sizeof(feat), fl, " SSE3");
    if (cp1.ecx & (1 << 9))  buf_append(feat, sizeof(feat), fl, " SSSE3");
    if (cp1.ecx & (1 << 19)) buf_append(feat, sizeof(feat), fl, " SSE4.1");
    if (cp1.ecx & (1 << 20)) buf_append(feat, sizeof(feat), fl, " SSE4.2");
    if (cp1.ecx & (1 << 28)) buf_append(feat, sizeof(feat), fl, " AVX");
    if (cp1.ecx & (1 << 12)) buf_append(feat, sizeof(feat), fl, " FMA");
    if (cp1.ecx & (1 << 31)) buf_append(feat, sizeof(feat), fl, " RDRAND");
    out.print(klog::level::INFO, "%s\n", feat);

    char efeat[128]; size_t el = 0; efeat[0] = '\0';
    buf_append(efeat, sizeof(efeat), el, "  Ext Features:");
    if (cp1.ecx & (1 << 5))  buf_append(efeat, sizeof(efeat), el, " VMX");
    if (cp1.ecx & (1 << 21)) buf_append(efeat, sizeof(efeat), el, " x2APIC");
    if (cp7.ebx & (1 << 1))  buf_append(efeat, sizeof(efeat), el, " AVX2");
    if (cp7.ebx & (1 << 31)) buf_append(efeat, sizeof(efeat), el, " AVX512F");
    out.print(klog::level::INFO, "%s\n", efeat);

    out.print(klog::level::INFO, "  APIC ID: %llu\n", (unsigned long long)query_apicid());
    return ok;
}

// ── rdmsr ─────────────────────────────────────────────────────

KURD_t cmd_rdmsr(const line_t* line, exec_log_slice& out) {
    KURD_t ok = make_ok();
    ok.event_code = INFR_LOCATIONS::KSHELL_EVENTS::COMMAND_EXECUTE;

    if (line->token_count < 2) {
        out.print(klog::level::ERROR, "[ERROR] Usage: rdmsr <address>\n");
        return ok;
    }

    uint64_t addr;
    if (!token_to_uint64(line->tokens[1], &addr) || addr > 0xFFFFFFFF) {
        out.print(klog::level::ERROR, "[ERROR] Invalid MSR address\n");
        return ok;
    }

    uint64_t val = rdmsr((uint32_t)addr);
    out.print(klog::level::INFO, "MSR[0x%llx] = 0x%llx\n",
              (unsigned long long)addr, (unsigned long long)val);

    // Common MSR bitfield parsing
    if (addr == 0x1B) { // IA32_APIC_BASE
        out.print(klog::level::INFO, "  BSP=%llu x2APIC=%llu xAPIC=%llu Base=0x%llx\n",
                  (unsigned long long)((val >> 8) & 1),
                  (unsigned long long)((val >> 10) & 1),
                  (unsigned long long)((val >> 11) & 1),
                  (unsigned long long)(val & ~0xFFFULL));
    }
    if (addr == 0x3A) { // IA32_FEATURE_CONTROL
        out.print(klog::level::INFO, "  Lock=%llu VMXON=%llu VMXSMX=%llu\n",
                  (unsigned long long)(val & 1),
                  (unsigned long long)((val>>1)&1),
                  (unsigned long long)((val>>2)&1));
    }
    if (addr == 0x3B) { // IA32_TSC_ADJUST
        out.print(klog::level::INFO, "  TSC Adjust: %lld\n",
                  (long long)(int64_t)(int32_t)(val & 0xFFFFFFFF));
    }
    return ok;
}


// ── wrmsr ─────────────────────────────────────────────────────

KURD_t cmd_wrmsr(const line_t* line, exec_log_slice& out) {
    KURD_t ok = make_ok();
    ok.event_code = INFR_LOCATIONS::KSHELL_EVENTS::COMMAND_EXECUTE;

    if (line->token_count < 3) {
        out.print(klog::level::ERROR, "[ERROR] Usage: wrmsr <address> <value>\n");
        return ok;
    }

    uint64_t addr, value;
    if (!token_to_uint64(line->tokens[1], &addr) || addr > 0xFFFFFFFF ||
        !token_to_uint64(line->tokens[2], &value)) {
        out.print(klog::level::ERROR, "[ERROR] Invalid address or value\n");
        return ok;
    }

    uint64_t old = rdmsr((uint32_t)addr);
    wrmsr_func((uint32_t)addr, value);
    out.print(klog::level::INFO, "[wrmsr] old=0x%llx new=0x%llx\n",
              (unsigned long long)old, (unsigned long long)value);
    return ok;
}

// ── rdtsc ─────────────────────────────────────────────────────

KURD_t cmd_rdtsc(const line_t* line, exec_log_slice& out) {
    KURD_t ok = make_ok();
    ok.event_code = INFR_LOCATIONS::KSHELL_EVENTS::COMMAND_EXECUTE;

    uint64_t tsc = rdtsc();
    out.print(klog::level::INFO, "TSC = %llu  (0x%llx)\n",
              (unsigned long long)tsc, (unsigned long long)tsc);

    extern bool is_tsc_reliable;
    // tsc_fs_per_cycle 的真身是 uint32_t（tsc.cpp:14，ktime.h 同款声明）。
    // 此处原先写的是 `extern uint64_t` —— 同名符号按 64 位解释，读值时会把
    // 相邻内存一并吞进来（UB）。引 ktime.h 后由编译器暴露，一并改正。
    if (is_tsc_reliable && tsc_fs_per_cycle > 0) {
        uint64_t ns = (tsc / 1000000) * (tsc_fs_per_cycle / 1000);
        out.print(klog::level::INFO, "  ~%llu ns since boot  (freq=%llu fs/cycle)\n",
                  (unsigned long long)ns, (unsigned long long)tsc_fs_per_cycle);
    } else {
        out.print(klog::level::INFO, "  (TSC unreliable or freq unknown)\n");
    }
    return ok;
}

// ── inb/inw/inl ───────────────────────────────────────────────

KURD_t cmd_inb(const line_t* line, exec_log_slice& out) {
    KURD_t ok = make_ok();
    ok.event_code = INFR_LOCATIONS::KSHELL_EVENTS::COMMAND_EXECUTE;

    if (line->token_count < 2) {
        out.print(klog::level::ERROR, "[ERROR] Usage: inb <port> [count]\n");
        return ok;
    }
    uint64_t port, count = 1;
    if (!token_to_uint64(line->tokens[1], &port) || port > 0xFFFF) {
        out.print(klog::level::ERROR, "[ERROR] invalid port\n"); return ok;
    }
    if (line->token_count >= 3 && !token_to_uint64(line->tokens[2], &count)) {
        out.print(klog::level::ERROR, "[ERROR] invalid count\n"); return ok;
    }
    if (count > 256) count = 256;

    char line_buf[4096]; size_t bl = 0; line_buf[0] = '\0';
    for (uint64_t i = 0; i < count; i++) {
        uint8_t v = inb((uint16_t)(port + i));
        buf_append_num(line_buf, sizeof(line_buf), bl, port + i, HEX);
        buf_append(line_buf, sizeof(line_buf), bl, " → ");
        if (v >= 0x20 && v < 0x7F) {
            buf_append(line_buf, sizeof(line_buf), bl, "'");
            if (bl + 1 < sizeof(line_buf)) { line_buf[bl++] = (char)v; line_buf[bl] = '\0'; }
            buf_append(line_buf, sizeof(line_buf), bl, "' ");
        }
        buf_append(line_buf, sizeof(line_buf), bl, "0x");
        buf_append_num(line_buf, sizeof(line_buf), bl, v, HEX);
        if (i < count - 1) buf_append(line_buf, sizeof(line_buf), bl, "  ");
    }
    out.print(klog::level::INFO, "%s\n", line_buf);
    return ok;
}

KURD_t cmd_inw(const line_t* line, exec_log_slice& out) {
    KURD_t ok = make_ok();
    ok.event_code = INFR_LOCATIONS::KSHELL_EVENTS::COMMAND_EXECUTE;

    if (line->token_count < 2) {
        out.print(klog::level::ERROR, "[ERROR] Usage: inw <port>\n");
        return ok;
    }
    uint64_t port;
    if (!token_to_uint64(line->tokens[1], &port) || port > 0xFFFF) {
        out.print(klog::level::ERROR, "[ERROR] invalid port\n"); return ok;
    }
    uint16_t v = inw((uint16_t)port);
    out.print(klog::level::INFO, "inw(0x%llx) = 0x%llx\n",
              (unsigned long long)port, (unsigned long long)v);
    return ok;
}

KURD_t cmd_inl(const line_t* line, exec_log_slice& out) {
    KURD_t ok = make_ok();
    ok.event_code = INFR_LOCATIONS::KSHELL_EVENTS::COMMAND_EXECUTE;

    if (line->token_count < 2) {
        out.print(klog::level::ERROR, "[ERROR] Usage: inl <port>\n");
        return ok;
    }
    uint64_t port;
    if (!token_to_uint64(line->tokens[1], &port) || port > 0xFFFF) {
        out.print(klog::level::ERROR, "[ERROR] invalid port\n"); return ok;
    }
    uint32_t v = inl((uint16_t)port);
    out.print(klog::level::INFO, "inl(0x%llx) = 0x%llx\n",
              (unsigned long long)port, (unsigned long long)v);
    return ok;
}

// ── outb/outw/outl ────────────────────────────────────────────

KURD_t cmd_outb(const line_t* line, exec_log_slice& out) {
    KURD_t ok = make_ok();
    ok.event_code = INFR_LOCATIONS::KSHELL_EVENTS::COMMAND_EXECUTE;

    if (line->token_count < 3) {
        out.print(klog::level::ERROR, "[ERROR] Usage: outb <port> <value>\n");
        return ok;
    }
    uint64_t port, val;
    if (!token_to_uint64(line->tokens[1], &port) || port > 0xFFFF ||
        !token_to_uint64(line->tokens[2], &val) || val > 255) {
        out.print(klog::level::ERROR, "[ERROR] invalid port or value\n"); return ok;
    }
    outb((uint8_t)val, (uint16_t)port);
    out.print(klog::level::INFO, "outb(0x%llx, 0x%llx)\n",
              (unsigned long long)port, (unsigned long long)val);
    return ok;
}

KURD_t cmd_outw(const line_t* line, exec_log_slice& out) {
    KURD_t ok = make_ok();
    ok.event_code = INFR_LOCATIONS::KSHELL_EVENTS::COMMAND_EXECUTE;

    if (line->token_count < 3) {
        out.print(klog::level::ERROR, "[ERROR] Usage: outw <port> <value>\n");
        return ok;
    }
    uint64_t port, val;
    if (!token_to_uint64(line->tokens[1], &port) || port > 0xFFFF ||
        !token_to_uint64(line->tokens[2], &val) || val > 0xFFFF) {
        out.print(klog::level::ERROR, "[ERROR] invalid port or value\n"); return ok;
    }
    outw((uint16_t)val, (uint16_t)port);
    out.print(klog::level::INFO, "outw(0x%llx, 0x%llx)\n",
              (unsigned long long)port, (unsigned long long)val);
    return ok;
}

KURD_t cmd_outl(const line_t* line, exec_log_slice& out) {
    KURD_t ok = make_ok();
    ok.event_code = INFR_LOCATIONS::KSHELL_EVENTS::COMMAND_EXECUTE;

    if (line->token_count < 3) {
        out.print(klog::level::ERROR, "[ERROR] Usage: outl <port> <value>\n");
        return ok;
    }
    uint64_t port, val;
    if (!token_to_uint64(line->tokens[1], &port) || port > 0xFFFF ||
        !token_to_uint64(line->tokens[2], &val) || val > 0xFFFFFFFF) {
        out.print(klog::level::ERROR, "[ERROR] invalid port or value\n"); return ok;
    }
    outl((uint32_t)val, (uint16_t)port);
    out.print(klog::level::INFO, "outl(0x%llx, 0x%llx)\n",
              (unsigned long long)port, (unsigned long long)val);
    return ok;
}

// ── apic ─────────────────────────────────────────────────────

KURD_t cmd_apic(const line_t* line, exec_log_slice& out) {
    (void)line;
    KURD_t ok = make_ok();
    ok.event_code = INFR_LOCATIONS::KSHELL_EVENTS::COMMAND_EXECUTE;

    uint32_t apic_id = query_x2apicid();
    uint32_t x2apic_id = 0;
    bool x2apic = is_x2apic_supported();

    out.print(klog::level::INFO, "=== APIC Status ===\n");
    out.print(klog::level::INFO, "  APIC mode: %s\n", (x2apic ? "x2APIC" : "xAPIC"));
    out.print(klog::level::INFO, "  APIC ID:   %llu (0x%llx)\n",
              (unsigned long long)apic_id, (unsigned long long)apic_id);

    // Read APIC version and TPR from MSR in x2APIC mode
    if (x2apic) {
        uint64_t ver = rdmsr(0x803);  // APIC_VERSION (offset 0x30)
        out.print(klog::level::INFO, "  Version:   %llu\n", (unsigned long long)(ver & 0xFF));
        uint64_t svr = rdmsr(0x80F); // SVR (offset 0xF0)
        out.print(klog::level::INFO, "  SVR:       0x%llx%s\n",
                  (unsigned long long)svr, (svr & (1ull<<8)) ? " [ENABLED]" : "");

        uint64_t tpr = rdmsr(0x808); // TPR (offset 0x80)
        out.print(klog::level::INFO, "  TPR:       0x%llx\n", (unsigned long long)tpr);

        // LVT entries
        uint64_t lvt_timer   = rdmsr(0x832); // LVT_TIMER
        uint64_t lvt_error   = rdmsr(0x833); // LVT_ERROR
        uint64_t lvt_lint0   = rdmsr(0x834); // LVT_LINT0
        uint64_t lvt_lint1   = rdmsr(0x835); // LVT_LINT1
        out.print(klog::level::INFO, "  LVT Timer:  0x%llx\n", (unsigned long long)lvt_timer);
        out.print(klog::level::INFO, "  LVT Error:  0x%llx\n", (unsigned long long)lvt_error);
        out.print(klog::level::INFO, "  LVT LINT0:  0x%llx\n", (unsigned long long)lvt_lint0);
        out.print(klog::level::INFO, "  LVT LINT1:  0x%llx\n", (unsigned long long)lvt_lint1);
    } else {
        out.print(klog::level::INFO, "  (use rdmsr 0x1B for xAPIC base)\n");
    }
    return ok;
}

// ── cr ────────────────────────────────────────────────────────

static uint64_t read_cr0() { uint64_t v; asm("mov %%cr0, %0" : "=r"(v)); return v; }
static uint64_t read_cr2() { uint64_t v; asm("mov %%cr2, %0" : "=r"(v)); return v; }
static uint64_t read_cr3() { uint64_t v; asm("mov %%cr3, %0" : "=r"(v)); return v; }
static uint64_t read_cr4() { uint64_t v; asm("mov %%cr4, %0" : "=r"(v)); return v; }

KURD_t cmd_cr(const line_t* line, exec_log_slice& out) {
    KURD_t ok = make_ok();
    ok.event_code = INFR_LOCATIONS::KSHELL_EVENTS::COMMAND_EXECUTE;

    if (line->token_count < 2) {
        out.print(klog::level::ERROR, "[ERROR] Usage: cr <0|2|3|4>\n");
        return ok;
    }

    uint64_t reg;
    if (!token_to_uint64(line->tokens[1], &reg)) {
        out.print(klog::level::ERROR, "[ERROR] invalid register\n"); return ok;
    }

    uint64_t val;
    switch (reg) {
        case 0: val = read_cr0();
            out.print(klog::level::INFO, "CR0 = 0x%llx\n", (unsigned long long)val);
            out.print(klog::level::INFO, "  PE=%llu MP=%llu EM=%llu TS=%llu ET=%llu NE=%llu\n",
                      (unsigned long long)((val>>0)&1), (unsigned long long)((val>>1)&1),
                      (unsigned long long)((val>>2)&1), (unsigned long long)((val>>3)&1),
                      (unsigned long long)((val>>4)&1), (unsigned long long)((val>>5)&1));
            out.print(klog::level::INFO, "  WP=%llu AM=%llu NW=%llu CD=%llu PG=%llu\n",
                      (unsigned long long)((val>>16)&1), (unsigned long long)((val>>18)&1),
                      (unsigned long long)((val>>29)&1), (unsigned long long)((val>>30)&1),
                      (unsigned long long)((val>>31)&1));
            break;
        case 2: val = read_cr2();
            out.print(klog::level::INFO, "CR2 = 0x%llx  (Page Fault Linear Address)\n",
                      (unsigned long long)val);
            break;
        case 3: val = read_cr3();
            out.print(klog::level::INFO, "CR3 = 0x%llx  PML4 Physical Base = 0x%llx\n",
                      (unsigned long long)val, (unsigned long long)(val & ~0xFFFULL));
            break;
        case 4: val = read_cr4();
            out.print(klog::level::INFO, "CR4 = 0x%llx\n", (unsigned long long)val);
            out.print(klog::level::INFO, "  VME=%llu PVI=%llu TSD=%llu DE=%llu PSE=%llu PAE=%llu\n",
                      (unsigned long long)((val>>0)&1), (unsigned long long)((val>>1)&1),
                      (unsigned long long)((val>>2)&1), (unsigned long long)((val>>3)&1),
                      (unsigned long long)((val>>4)&1), (unsigned long long)((val>>5)&1));
            out.print(klog::level::INFO, "  MCE=%llu PGE=%llu PCE=%llu OSFXSR=%llu OSXMMEXCPT=%llu\n",
                      (unsigned long long)((val>>6)&1), (unsigned long long)((val>>7)&1),
                      (unsigned long long)((val>>8)&1), (unsigned long long)((val>>9)&1),
                      (unsigned long long)((val>>10)&1));
            out.print(klog::level::INFO, "  SMEP=%llu SMAP=%llu PKE=%llu\n",
                      (unsigned long long)((val>>20)&1), (unsigned long long)((val>>21)&1),
                      (unsigned long long)((val>>22)&1));
            // FSGSBASE / PCIDE / OSXSAVE / UMIP / LA57 单列一行：曾因只看到
            // 上一行没有 FSGSBASE 而把 0x3706e8 误判成「bit16=0」（实际是 1）。
            out.print(klog::level::INFO, "  FSGSBASE=%llu PCIDE=%llu OSXSAVE=%llu UMIP=%llu LA57=%llu\n",
                      (unsigned long long)((val>>16)&1), (unsigned long long)((val>>17)&1),
                      (unsigned long long)((val>>18)&1), (unsigned long long)((val>>11)&1),
                      (unsigned long long)((val>>12)&1));
            break;
        default:
            out.print(klog::level::ERROR, "[ERROR] CR%llu not supported (use 0/2/3/4)\n",
                      (unsigned long long)reg);
            return ok;
    }
    return ok;
}

// ── fpu ──────────────────────────────────────────────────────
//
// 三组环境（TCG/KVM/SPDB）的取证入口：启动横幅走 init_printk，但
// var/boot.cfg 里 log.uart=0 时它不进串口，串口从 boot.cfg: unpack 直接到
// ##KSH_READY##。所以把「模板参数 + 每核 XCR0 快照 + 当前 CR0.TS」做成一条
// 只读命令，不依赖任何启动日志开关。
//
// 输出格式刻意固定（可 grep）：
//   [fpu] xcr0=0x... area=... std=... cmp=... save=XSAVES
//   [fpu] cpu=<c> xgetbv=0x... ok=<0|1>
//   [fpu] ts=<0|1>
// 每个非 0 快照槽一行；ok = 该核 xcr0 是否等于 BSP 发布的全局值。
static const char* fpu_save_name(uint32_t k) {
    switch (static_cast<fpu::save_kind>(k)) {
        case fpu::save_kind::XSAVES:   return "XSAVES";
        case fpu::save_kind::XSAVEOPT: return "XSAVEOPT";
        case fpu::save_kind::XSAVE:    return "XSAVE";
    }
    return "?";
}

KURD_t cmd_fpu(const line_t* line, exec_log_slice& out) {
    (void)line;
    KURD_t ok = make_ok();
    ok.event_code = INFR_LOCATIONS::KSHELL_EVENTS::COMMAND_EXECUTE;

    if (__atomic_load_n(&fpu::g_fpu.ready, __ATOMIC_ACQUIRE) == 0) {
        out.print(klog::level::INFO, "[fpu] not ready\n");
        return ok;
    }

    const uint64_t xcr0 = __atomic_load_n(&fpu::g_fpu.xcr0, __ATOMIC_ACQUIRE);
    out.print(klog::level::INFO,
              "[fpu] xcr0=0x%llx area=%u std=%u cmp=%u save=%s\n",
              (unsigned long long)xcr0,
              (unsigned)fpu::g_fpu.area_size,
              (unsigned)fpu::g_fpu.std_size,
              (unsigned)fpu::g_fpu.cmp_size,
              fpu_save_name(fpu::g_fpu.save_kind));

    // 只读每核快照；非 0 槽 = 该核已经跑过 boot_probe_bsp / boot_load_ap。
    for (uint32_t c = 0; c < 64; ++c) {
        const uint64_t got = fpu::g_fpu.cpu_xcr0[c];
        if (got == 0) continue;
        out.print(klog::level::INFO, "[fpu] cpu=%u xgetbv=0x%llx ok=%u\n",
                  (unsigned)c, (unsigned long long)got,
                  (unsigned)(got == xcr0 ? 1u : 0u));
    }

    out.print(klog::level::INFO,
              "[fpu] lazy allocs=%llu live=%llu bytes=%llu\n",
              (unsigned long long)__atomic_load_n(&fpu::g_fpu.lazy_allocs,
                                                  __ATOMIC_RELAXED),
              (unsigned long long)__atomic_load_n(&fpu::g_fpu.live_areas,
                                                  __ATOMIC_RELAXED),
              (unsigned long long)__atomic_load_n(&fpu::g_fpu.lazy_bytes,
                                                  __ATOMIC_RELAXED));

    const uint64_t cr0 = read_cr0();
    out.print(klog::level::INFO, "[fpu] ts=%u\n", (unsigned)((cr0 >> 3) & 1u));
    return ok;
}

// ── hpet ──────────────────────────────────────────────────────

KURD_t cmd_hpet(const line_t* line, exec_log_slice& out) {
    (void)line;
    KURD_t ok = make_ok();
    ok.event_code = INFR_LOCATIONS::KSHELL_EVENTS::COMMAND_EXECUTE;

    if (readonly_timer == nullptr) {
        out.print(klog::level::ERROR, "[ERROR] HPET not available\n");
        return ok;
    }

    uint64_t ts = readonly_timer->get_time_stamp_in_us();
    out.print(klog::level::INFO, "=== HPET ===\n");
    out.print(klog::level::INFO, "  Timestamp: %llu us (%llu ms)\n",
              (unsigned long long)ts, (unsigned long long)(ts/1000));
    return ok;
}

// ── date ────────────────────────────────────────────────────────
//
// 宏观墙钟查询：一行同时给 **epoch**（跨机可比）与 **mono_us**（与 kshell
// 日志行首 `[ts]` 前缀同源），于是本次日志里任意一行都能换算成墙钟：
//
//     epoch_at_line = epoch - (mono_us - ts) / 1e6
//
// 为什么两个都必须给：`[ts]` 是 ktime 单调微秒（`now_ts_us()` ==
// `ktime::get_microsecond_stamp()`），起点是本次开机，**跨机不可比**；epoch
// 才是对得上对端 `date +%s` 的绝对时间。只给其一都完不成跨机对齐 ——
// 实机 D1 前三轮就是因为两边都只有单调时间，tester 与 SUT 的窗口才对不上。
//
// epoch 口径：`macro_tm_to_epoch_sec()` 按 **UTC** 算（days*86400 + h*3600
// + …，不加时区偏移），前提是 CMOS 存 UTC（LpVice `RTC in local TZ: no`
// 已证）。若某台机器 CMOS 存本地时间，epoch 会整体偏移一个时区 —— 上机
// 第一次务必与对端 `date +%s` 对表，对不上就是这条假设破了。
//
// 精度：CMOS 只有秒级，`rtc_read_time()` 不填 `millisecond`（首读恒 0），
// 故只打到秒。对齐用途是区分相隔 ≥20 s 的实验窗口，秒级足够。
KURD_t cmd_date(const line_t* line, exec_log_slice& out) {
    (void)line;
    KURD_t ok = make_ok();
    ok.event_code = INFR_LOCATIONS::KSHELL_EVENTS::COMMAND_EXECUTE;

    // 先取 epoch（首调会读 CMOS 并锚定），再取单调钟：两者是相邻采样，
    // 差值落在 CMOS 读取耗时内，不影响秒级对齐。
    const macro_tm t = ktime::GetTime_in_os();
    const uint64_t mono_us = ktime::get_microsecond_stamp();

    if (t.year < 1970) {
        // CMOS 读失败 → rtc_read_time 清零结构体。按 wall_clock.h 契约，
        // 不把 1970-01-01 当合法墙钟打出去；mono_us 仍可信，单独给。
        out.print(klog::level::ERROR,
                  "[ERROR] date: no wall clock (rtc read failed) "
                  "mono_us=%llu\n",
                  (unsigned long long)mono_us);
        return ok;
    }

    out.print(klog::level::INFO,
              "date: epoch=%llu utc=%04u-%02u-%02u %02u:%02u:%02u "
              "mono_us=%llu\n",
              (unsigned long long)macro_tm_to_epoch_sec(&t),
              (unsigned)t.year, (unsigned)t.month, (unsigned)t.day,
              (unsigned)t.hour, (unsigned)t.minute, (unsigned)t.second,
              (unsigned long long)mono_us);
    return ok;
}

// ════════════════════════════════════════════════════════════════
// kshell_v2 命令表 + 登记函数
//   （原先集中在 utils/kshell_commands_regist.cpp 的 g_x86_command_table
//     搬来此处；风险等级/确认取自原表，保持不变。）
// ════════════════════════════════════════════════════════════════

static const kshell_v2_cmd_t g_x86_v2_command_table[] = {
    {"cpuid",    "CPUID query <leaf> [subleaf]",
        cmd_cpuid,    command_risk_level_t::SAFE, false},
    {"cpuinfo",  "CPU comprehensive info",
        cmd_cpuinfo,  command_risk_level_t::SAFE, false},
    // 2026-12-07 实机事故：读一个未实现的 MSR（0x60，LBR CORE_TO 区间，
    // i5-1135G7 上没有）→ #GP → 整机 panic。内核没有 exception table，这种
    // 访问没有任何回收路径，所以「读 MSR」不是只读安全操作：它能把机器打崩，
    // 代价是一次 53 s 的全量转储 + 重启。降为 DANGEROUS + 二次确认。
    {"rdmsr",    "Read MSR <address> (unimplemented MSR => #GP => panic)",
        cmd_rdmsr,    command_risk_level_t::DANGEROUS, true},
    {"wrmsr",    "Write MSR <address> <value> (same #GP hazard as rdmsr)",
        cmd_wrmsr,    command_risk_level_t::DANGEROUS, true},
    {"rdtsc",    "Read timestamp counter",
        cmd_rdtsc,    command_risk_level_t::SAFE, false},
    {"hpet",     "HPET timer query",
        cmd_hpet,     command_risk_level_t::SAFE, false},
    {"date",     "Wall clock: epoch + UTC + mono_us",
        cmd_date,     command_risk_level_t::SAFE, false},
    {"inb",      "Read IO port byte <port> [count]",
        cmd_inb,      command_risk_level_t::SAFE, false},
    {"inw",      "Read IO port word <port>",
        cmd_inw,      command_risk_level_t::SAFE, false},
    {"inl",      "Read IO port dword <port>",
        cmd_inl,      command_risk_level_t::SAFE, false},
    {"outb",     "Write IO port byte <port> <value>",
        cmd_outb,     command_risk_level_t::SAFE, false},
    {"outw",     "Write IO port word <port> <value>",
        cmd_outw,     command_risk_level_t::SAFE, false},
    {"outl",     "Write IO port dword <port> <value>",
        cmd_outl,     command_risk_level_t::SAFE, false},
    {"apic",     "APIC status query",
        cmd_apic,     command_risk_level_t::SAFE, false},
    {"cr",       "Read control register <0|2|3|4>",
        cmd_cr,       command_risk_level_t::SAFE, false},
    {"fpu",      "FPU/xstate template + per-CPU XCR0 snapshot",
        cmd_fpu,      command_risk_level_t::SAFE, false},
};

static constexpr size_t X86_V2_CMD_COUNT =
    sizeof(g_x86_v2_command_table) / sizeof(g_x86_v2_command_table[0]);

void register_x86_kshell_v2_commands() {
    kshell_v2::command_register_table(g_x86_v2_command_table, X86_V2_CMD_COUNT);
}
