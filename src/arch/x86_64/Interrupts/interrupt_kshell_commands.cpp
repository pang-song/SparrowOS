/**
 * @file interrupt_kshell_commands.cpp
 * @brief kshell 中断递送框架诊断命令
 *
 * s_int_spec  — 软中断函数表查询
 * out_int_spec — 硬件中断函数表查询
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

/* ────────────────────────────────────────────────────────────────
 * s_int_spec [vec]  — 软中断表
 * ──────────────────────────────────────────────────────────────── */
KURD_t cmd_s_int_spec(const line_t* line, exec_log_slice& out) {
    KURD_t ok = cmd_ok(INFR_LOCATIONS::KSHELL_EVENTS::COMMAND_EXECUTE);
    ok.event_code = INFR_LOCATIONS::KSHELL_EVENTS::COMMAND_EXECUTE;

    if (line->token_count == 2) {
        /* single vector */
        uint64_t vec;
        if (!token_to_uint64(line->tokens[1], &vec) || vec > 255) {
            out.print(klog::level::ERROR, "s_int_spec: invalid vector (0-255)\n");
            return ok;
        }
        out.print(klog::level::INFO, "s_int[%u] = 0x%llx  %s\n",
                  (unsigned)vec,
                  (unsigned long long)(uint64_t)soft_interrupt_functions[vec],
                  soft_interrupt_functions[vec]
                      ? sym_name_of((uint64_t)soft_interrupt_functions[vec])
                      : "(null)");
        return ok;
    }

    /* full dump */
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
    return ok;
}

/* ────────────────────────────────────────────────────────────────
 * out_int_spec [proc_id] [vec]  — 硬件中断表
 * ──────────────────────────────────────────────────────────────── */
KURD_t cmd_out_int_spec(const line_t* line, exec_log_slice& out) {
    KURD_t ok = cmd_ok(INFR_LOCATIONS::KSHELL_EVENTS::COMMAND_EXECUTE);

    if (line->token_count >= 2) {
        uint64_t pid;
        if (!token_to_uint64(line->tokens[1], &pid) ||
            pid >= logical_processor_count) {
            out.print(klog::level::ERROR, "out_int_spec: invalid processor_id (0-%u)\n",
                      (unsigned)(logical_processor_count - 1));
            return ok;
        }

        gs_complex_t* cx = (gs_complex_t*)(conjucnt_GSs.vbase() + pid * GS_COMPLEX_STRIDE);
        interrupt_token_t* slice = cx->tokens;

        if (line->token_count >= 3) {
            /* preciser: pid + vec */
            uint64_t vec;
            if (!token_to_uint64(line->tokens[2], &vec) || vec > 255) {
                out.print(klog::level::ERROR, "out_int_spec: invalid vector (0-255)\n");
                return ok;
            }
            out.print(klog::level::INFO, "out_int[pid=%u][%u] = 0x%llx  %s\n",
                      (unsigned)pid, (unsigned)vec,
                      (unsigned long long)(uint64_t)slice[vec].func,
                      slice[vec].func
                          ? sym_name_of((uint64_t)slice[vec].func)
                          : "(null)");
        } else {
            /* all vecs on this processor */
            out.print(klog::level::INFO, "=== hard-interrupt table for processor %u ===\n",
                      (unsigned)pid);
            bool any = false;
            for (uint16_t v = 32; v <= 255; v++) {
                if (slice[v].func) {
                    out.print(klog::level::INFO, "  [%u] 0x%llx  %s\n",
                              (unsigned)v,
                              (unsigned long long)(uint64_t)slice[v].func,
                              sym_name_of((uint64_t)slice[v].func));
                    any = true;
                }
            }
            if (!any)
                out.print(klog::level::INFO, "  (empty)\n");
        }
        return ok;
    }

    /* full dump: all processors, all vecs */
    uint32_t pc = logical_processor_count;
    for (uint32_t p = 0; p < pc; p++) {
        out.print(klog::level::INFO, "=== hard-interrupt table for processor %u ===\n",
                  (unsigned)p);
        gs_complex_t* cx = (gs_complex_t*)(conjucnt_GSs.vbase() + p * GS_COMPLEX_STRIDE);
        interrupt_token_t* slice = cx->tokens;
        bool any = false;
        for (uint16_t v = 32; v <= 255; v++) {
            if (slice[v].func) {
                out.print(klog::level::INFO, "  [%u] 0x%llx  %s\n",
                          (unsigned)v,
                          (unsigned long long)(uint64_t)slice[v].func,
                          sym_name_of((uint64_t)slice[v].func));
                any = true;
            }
        }
        if (!any)
            out.print(klog::level::INFO, "  (empty)\n");
    }
    return ok;
}

/* ────────────────────────────────────────────────────────────────
 * out_int_count [proc_id] [vec] — 每核硬件中断递送计数
 *
 * 计数点在 idt_vec_demux_entry（软中断分支之后）/ fred_vec_demux_hw_dispatch
 * 入口：只统计真·外部中断、IPI 与 spurious，不含 int N 软中断。
 *   · 无参        ：所有 CPU 的非零向量
 *   · proc_id     ：该核的非零向量
 *   · proc_id vec ：该核该向量的计数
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

        if (has_vec) {
            out.print(klog::level::INFO, "out_int_count[pid=%u][%u] = %llu\n",
                      (unsigned)p, (unsigned)want_vec,
                      (unsigned long long)cnt[want_vec]);
            continue;
        }

        out.print(klog::level::INFO, "=== out-interrupt count for processor %u ===\n",
                  (unsigned)p);
        bool any = false;
        for (uint16_t v = 32; v <= 255; v++) {
            if (cnt[v] == 0) continue;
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
    {"s_int_spec",   "Soft-interrupt function table [vec]",
        cmd_s_int_spec,   command_risk_level_t::SAFE, false},
    {"out_int_spec", "Hard-interrupt function table [proc_id] [vec]",
        cmd_out_int_spec, command_risk_level_t::SAFE, false},
    {"excstat",      "Per-CPU hardware exception counters: excstat [reset]",
        cmd_excstat,      command_risk_level_t::SAFE, false},
    {"out_int_count", "Per-CPU hardware interrupt delivery counters [proc_id] [vec]",
        cmd_out_int_count, command_risk_level_t::SAFE, false},
};

static constexpr size_t INTR_V2_CMD_COUNT =
    sizeof(g_intr_v2_command_table) / sizeof(g_intr_v2_command_table[0]);

void register_intr_kshell_v2_commands() {
    kshell_v2::command_register_table(g_intr_v2_command_table, INTR_V2_CMD_COUNT);
}
