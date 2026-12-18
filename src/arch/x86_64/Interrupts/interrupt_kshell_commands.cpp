/**
 * @file interrupt_kshell_commands.cpp
 * @brief kshell 中断递送框架诊断命令
 *
 * s_int_spec   — 软中断函数表 + 每核软中断递送计数
 * out_int_count — 每核硬件中断函数表 + 递送计数
 * x2apic_map   — processor_id -> x2apic_id 映射（只读）
 *
 * @note kshell_v2 适配：命令输出改走 exec_log_slice（每条命令一片），
 *       级别用 klog::level_t，不再用旧 kout 流式拼接。
 */
#include "shell/kshell_v2.h"
#include "log/exec_log_slice.h"
#include "debug/kptrace.h"
#include "arch/x86_64/Interrupt_system/x86_vecs_deliver_mgr.h"
#include "arch/x86_64/Interrupt_system/loacl_processor.h"
#include "arch/x86_64/abi/GS_complex.h"
#include "arch/x86_64/Interrupt_system/exc_stats.h"
#include "arch/x86_64/cpuid_intel.h"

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

extern soft_interrupt_func_t soft_interrupt_functions[256];
extern uint32_t logical_processor_count;
extern vm_interval conjucnt_GSs;

static KURD_t cmd_ok(uint8_t evt) {
    return {result_code::SUCCESS, 0, module_code::INFRA,
            INFR_LOCATIONS::KSHELL, evt, level_code::INFO, err_domain::CORE_MODULE};
}

/* return symbol name for a kernel address, or "<no-sym>" */
static const char* sym_name_of(uint64_t addr) {
    const char* name = ksymmanager::name_at((vaddr_t)addr);
    return name ? name : "<no-sym>";
}

static bool tok_eq_lit(const token_t& t, const char* s) {
    if (!t.str || !s) return false;
    size_t n = 0;
    while (s[n] != '\0') ++n;
    if (t.len != n) return false;
    for (size_t i = 0; i < n; ++i) {
        if (t.str[i] != s[i]) return false;
    }
    return true;
}

/* ────────────────────────────────────────────────────────────────
 * s_int_spec [--processor_id <id>] [vec] — 软中断函数表 + 每核递送计数
 *
 * 软中断函数表 soft_interrupt_functions[256] 全局唯一；递送计数
 * gs_complex_t::soft_interrupt_count[256] 按处理器独立。
 *   · 无参/仅 --processor_id：打印全局函数表，再打印所有（或指定）处理器的计数
 *   · 带 vec：打印该向量的函数地址 + 符号名，以及所有（或指定）处理器的计数
 * ──────────────────────────────────────────────────────────────── */
KURD_t cmd_s_int_spec(const line_t* line, exec_log_slice& out) {
    KURD_t ok = cmd_ok(INFR_LOCATIONS::KSHELL_EVENTS::COMMAND_EXECUTE);
    ok.event_code = INFR_LOCATIONS::KSHELL_EVENTS::COMMAND_EXECUTE;

    uint32_t first = 0;
    uint32_t last  = logical_processor_count;
    bool     has_vec  = false;
    uint64_t want_vec = 0;

    for (size_t i = 1; i < line->token_count; ++i) {
        const token_t& tok = line->tokens[i];
        if (tok_eq_lit(tok, "--processor_id")) {
            uint64_t pid;
            if (i + 1 >= line->token_count ||
                !token_to_uint64(line->tokens[i + 1], &pid) ||
                pid >= logical_processor_count) {
                out.print(klog::level::ERROR, "s_int_spec: invalid processor_id (0-%u)\n",
                          (unsigned)(logical_processor_count - 1));
                return ok;
            }
            first = (uint32_t)pid;
            last  = first + 1;
            ++i;
            continue;
        }
        if (!has_vec) {
            if (!token_to_uint64(tok, &want_vec) || want_vec > 255) {
                out.print(klog::level::ERROR, "s_int_spec: invalid vector (0-255)\n");
                return ok;
            }
            has_vec = true;
            continue;
        }
        out.print(klog::level::ERROR,
                  "s_int_spec: usage: s_int_spec [--processor_id <id>] [vec]\n");
        return ok;
    }

    if (has_vec) {
        out.print(klog::level::INFO, "s_int[%u] = 0x%llx  %s\n",
                  (unsigned)want_vec,
                  (unsigned long long)(uint64_t)soft_interrupt_functions[want_vec],
                  soft_interrupt_functions[want_vec]
                      ? sym_name_of((uint64_t)soft_interrupt_functions[want_vec])
                      : "(null)");
    } else {
        /* full table (global) */
        out.print(klog::level::INFO, "=== soft-interrupt function table ===\n");
        bool any = false;
        for (uint16_t v = 32; v <= 255; v++) {
            if (soft_interrupt_functions[v]) {
                out.print(klog::level::INFO, "  [%u] 0x%llx  %s\n",
                          (unsigned)v,
                          (unsigned long long)(uint64_t)soft_interrupt_functions[v],
                          sym_name_of((uint64_t)soft_interrupt_functions[v]));
                any = true;
            }
        }
        if (!any)
            out.print(klog::level::INFO, "  (empty)\n");
    }

    /* per-processor counters */
    for (uint32_t p = first; p < last; ++p) {
        const gs_complex_t* cx =
            (const gs_complex_t*)(conjucnt_GSs.vbase() + p * GS_COMPLEX_STRIDE);
        const uint64_t* cnt = cx->soft_interrupt_count;

        if (has_vec) {
            out.print(klog::level::INFO, "  s_int_count[pid=%u][%u] = %llu\n",
                      (unsigned)p, (unsigned)want_vec,
                      (unsigned long long)cnt[want_vec]);
            continue;
        }

        out.print(klog::level::INFO, "=== soft-interrupt count for processor %u ===\n",
                  (unsigned)p);
        bool any = false;
        for (uint16_t v = 32; v <= 255; v++) {
            if (cnt[v] == 0 && soft_interrupt_functions[v] == nullptr) continue;
            out.print(klog::level::INFO, "  [%u] count=%llu\n",
                      (unsigned)v, (unsigned long long)cnt[v]);
            any = true;
        }
        if (!any)
            out.print(klog::level::INFO, "  (empty)\n");
    }
    return ok;
}

/* ────────────────────────────────────────────────────────────────
 * out_int_count [proc_id] [vec] — 每核硬件中断函数 + 递送计数
 *
 * 计数点在 idt_vec_demux_entry（软中断分支之后）/ fred_vec_demux_hw_dispatch
 * 入口：只统计真·外部中断、IPI 与 spurious，不含 int N 软中断。
 * 原 out_int_spec 的函数地址 + 符号名打印已合并到本命令，每条同时给出
 * 函数表项与递送计数：
 *   · 无参        ：所有 CPU 的向量 32..255（计数非零或登记了函数）
 *   · proc_id     ：该核的上述向量
 *   · proc_id vec ：该核该向量的函数与计数
 * 与 excstat（架构异常 0..31）是独立统计；excstat reset 不清这张表。
 * ──────────────────────────────────────────────────────────────── */
KURD_t cmd_out_int_count(const line_t* line, exec_log_slice& out) {
    KURD_t ok = cmd_ok(INFR_LOCATIONS::KSHELL_EVENTS::COMMAND_EXECUTE);

    uint32_t first = 0;
    uint32_t last  = logical_processor_count;
    uint64_t want_vec = 0;
    bool     has_vec  = false;

    if (line->token_count >= 2) {
        uint64_t pid;
        if (!token_to_uint64(line->tokens[1], &pid) ||
            pid >= logical_processor_count) {
            out.print(klog::level::ERROR, "out_int_count: invalid processor_id (0-%u)\n",
                      (unsigned)(logical_processor_count - 1));
            return ok;
        }
        first = (uint32_t)pid;
        last  = first + 1;

        if (line->token_count >= 3) {
            if (!token_to_uint64(line->tokens[2], &want_vec) || want_vec > 255) {
                out.print(klog::level::ERROR, "out_int_count: invalid vector (0-255)\n");
                return ok;
            }
            has_vec = true;
        }
    }

    for (uint32_t p = first; p < last; ++p) {
        const gs_complex_t* cx =
            (const gs_complex_t*)(conjucnt_GSs.vbase() + p * GS_COMPLEX_STRIDE);
        const uint64_t* cnt = cx->out_interrupt_count;
        const interrupt_token_t* slice = cx->tokens;

        if (has_vec) {
            const uint64_t fn = (uint64_t)slice[want_vec].func;
            out.print(klog::level::INFO,
                      "out_int_count[pid=%u][%u] = %llu  func=0x%llx  %s\n",
                      (unsigned)p, (unsigned)want_vec,
                      (unsigned long long)cnt[want_vec],
                      (unsigned long long)fn,
                      slice[want_vec].func ? sym_name_of(fn) : "(null)");
            continue;
        }

        out.print(klog::level::INFO, "=== out-interrupt count for processor %u ===\n",
                  (unsigned)p);
        bool any = false;
        for (uint16_t v = 32; v <= 255; v++) {
            if (cnt[v] == 0 && slice[v].func == nullptr) continue;
            const uint64_t fn = (uint64_t)slice[v].func;
            out.print(klog::level::INFO, "  [%u] count=%llu  func=0x%llx  %s\n",
                      (unsigned)v, (unsigned long long)cnt[v],
                      (unsigned long long)fn,
                      slice[v].func ? sym_name_of(fn) : "(null)");
            any = true;
        }
        if (!any)
            out.print(klog::level::INFO, "  (empty)\n");
    }
    return ok;
}

/* ────────────────────────────────────────────────────────────────
 * x2apic_map — processor_id -> x2apic_id 映射（只读）
 *
 * 数据来源：每个 gs_complex_t 的 slots[PROCESSOR_ID_GS_INDEX]
 * （低 32 位 processor_id，高 32 位 x2APIC ID）。
 * ──────────────────────────────────────────────────────────────── */
KURD_t cmd_x2apic_map(const line_t* line, exec_log_slice& out) {
    (void)line;
    KURD_t ok = cmd_ok(INFR_LOCATIONS::KSHELL_EVENTS::COMMAND_EXECUTE);

    out.print(klog::level::INFO, "=== processor_id -> x2apic_id ===\n");
    for (uint32_t p = 0; p < logical_processor_count; ++p) {
        const uint32_t apicid = tran_get_x2apic_id(p);
        out.print(klog::level::INFO, "  processor_id %u -> x2apic_id %u (0x%x)\n",
                  (unsigned)p, (unsigned)apicid, (unsigned)apicid);
    }
    return ok;
}

/* ────────────────────────────────────────────────────────────────
 * excstat [reset] — 每 CPU 硬件异常计数（v0.0.0.2）
 *
 * 计数器由异常入口在硬件事件发生时自增（excstats::count），与日志通道
 * 独立 —— 这是「用户态异常确实发生过」的旁路证据。
 *   · 无参  ：打印所有 CPU 的非零向量计数 + 最近一次用户态斩杀现场
 *   · reset : 清零全部计数（跑用例前先清，delta 更直观）
 * ──────────────────────────────────────────────────────────────── */
KURD_t cmd_excstat(const line_t* line, exec_log_slice& out) {
    KURD_t ok = cmd_ok(INFR_LOCATIONS::KSHELL_EVENTS::COMMAND_EXECUTE);

    if (line->token_count >= 2) {
        const token_t& sub = line->tokens[1];
        const bool is_reset =
            sub.len == 5 && sub.str != nullptr &&
            sub.str[0] == 'r' && sub.str[1] == 'e' && sub.str[2] == 's' &&
            sub.str[3] == 'e' && sub.str[4] == 't';
        if (is_reset) {
            excstats::reset();
            out.print(klog::level::NOTICE, "excstat: counters cleared\n");
            return ok;
        }
        out.print(klog::level::ERROR, "excstat: usage: excstat [reset]\n");
        return ok;
    }

    const uint32_t pc = logical_processor_count;
    for (uint32_t p = 0; p < pc; ++p) {
        const gs_complex_t* cx =
            (const gs_complex_t*)(conjucnt_GSs.vbase() + p * GS_COMPLEX_STRIDE);
        const exc_stats_t& s = cx->exc_stats;
        out.print(klog::level::NOTICE,
                  "excstat cpu%u: user_kills=%llu\n",
                  (unsigned)p, (unsigned long long)s.user_kills);

        bool any = false;
        for (uint32_t v = 0; v < excstats::VECTOR_COUNT; ++v) {
            if (s.count[v] == 0 && s.user_count[v] == 0) continue;
            out.print(klog::level::INFO,
                      "  [%u] %s total=%llu user=%llu\n",
                      (unsigned)v, excstats::vector_name((uint8_t)v),
                      (unsigned long long)s.count[v],
                      (unsigned long long)s.user_count[v]);
            any = true;
        }
        if (!any) {
            out.print(klog::level::INFO, "  (no exception recorded)\n");
        }
        if (s.user_kills != 0) {
            out.print(klog::level::NOTICE,
                      "  last-kill: tid=0x%llx vec=%u(%s) err=0x%llx "
                      "rip=0x%llx cr2=0x%llx\n",
                      (unsigned long long)s.last_tid,
                      (unsigned)s.last_vector,
                      excstats::vector_name((uint8_t)s.last_vector),
                      (unsigned long long)s.last_errcode,
                      (unsigned long long)s.last_rip,
                      (unsigned long long)s.last_cr2);
        }
    }
    return ok;
}

// ════════════════════════════════════════════════════════════════
// kshell_v2 命令表 + 登记函数
//   （原先集中在 utils/kshell_commands_regist.cpp 的 g_intr_command_table
//     搬来此处；风险等级/确认取自原表，保持不变。）
// ════════════════════════════════════════════════════════════════

static const kshell_v2_cmd_t g_intr_v2_command_table[] = {
    {"s_int_spec",   "Soft-interrupt function table + per-CPU counters [--processor_id <id>] [vec]",
        cmd_s_int_spec,   command_risk_level_t::SAFE, false},
    {"excstat",      "Per-CPU hardware exception counters: excstat [reset]",
        cmd_excstat,      command_risk_level_t::SAFE, false},
    {"out_int_count", "Per-CPU hardware interrupt function table + counters [proc_id] [vec]",
        cmd_out_int_count, command_risk_level_t::SAFE, false},
    {"x2apic_map",   "processor_id -> x2apic_id mapping (read-only)",
        cmd_x2apic_map,   command_risk_level_t::SAFE, false},
};

static constexpr size_t INTR_V2_CMD_COUNT =
    sizeof(g_intr_v2_command_table) / sizeof(g_intr_v2_command_table[0]);

void register_intr_kshell_v2_commands() {
    kshell_v2::command_register_table(g_intr_v2_command_table, INTR_V2_CMD_COUNT);
}
