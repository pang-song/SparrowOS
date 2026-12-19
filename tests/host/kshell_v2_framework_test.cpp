// ════════════════════════════════════════════════════════════════
// kshell_v2_framework_test.cpp — kshell_v2 宿主【框架集成测试】
//
// 目标：用【mock 前端】驱动 kshell_v2::main_loop，验证命令层（注册 / 派发 /
//   风控确认 / 退出 / 统计）的端到端契约 —— 不碰任何内核硬件。
//
// 覆盖：
//   1) command_register_table 注册 mock 命令表（SAFE 一条 + DANGEROUS/need_confirm
//      一条 + 常失败一条），main_loop 跑通；
//   2) "help" → emit 收到命令清单；普通命令 → emit 收到记录（level/body/seq）；
//   3) DANGEROUS：confirm=false → 被拒（stats().denied+1，handler 不执行）；
//                 confirm=true  → 执行（handler 执行）；
//   4) "exit" → 循环退出；未知名 → unknown_commands；stats() 计数合理；seq 单调。
//
// 链接桩（本 TU 提供）：now_ts_us / strcmp_in_kernel / strlen_in_kernel /
//   register_{mem,intr,x86}_kshell_v2_commands（空实现，不链真实命令文件）。
// 链接件：../kshell_v2/kshell_v2.o ../log/exec_log_slice.o
//         ../log/kcirclebufflogMgr_v2.o ../log/vprintkv2.o ../utils/lock.o
// ════════════════════════════════════════════════════════════════
#include "shell/kshell_v2.h"
#include "log/exec_log_slice.h"

#include <cstdio>
#include <cstring>
#include <cstdint>
#include <cerrno>

// ════════════════════════════════════════════════════════════════
// 外部符号桩
// ════════════════════════════════════════════════════════════════
// 宿主真时钟（能真实就不造假；框架测试不断言具体 ts 值）
#include <ctime>
extern "C" uint64_t now_ts_us()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

extern "C" int strlen_in_kernel(const char* s)
{
    int n = 0;
    while (s && s[n]) ++n;
    return n;
}

extern "C" int strcmp_in_kernel(const char* a, const char* b, uint32_t max_strlen)
{
    uint32_t i = 0;
    while (i < max_strlen)
    {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca != cb) return (int)ca - (int)cb;
        if (ca == 0)  break;
        ++i;
    }
    return 0;
}

// 内建命令表登记桩：不链真实命令文件（它们需要硬件）。
void register_mem_kshell_v2_commands()  {}
void register_intr_kshell_v2_commands() {}
void register_x86_kshell_v2_commands()  {}
void register_i8042_kshell_v2_commands() {}
void register_blk_kshell_v2_commands() {}
void register_bdev_kshell_v2_commands() {}
void register_pcie_kshell_v2_commands() {}
void register_nvme_kshell_v2_commands() {}
void register_e1000e_kshell_v2_commands() {}
void register_r8169_kshell_v2_commands() {}
void register_rfs_trimmed_kshell_v2_commands() {}
void register_rfs_log_kshell_v2_commands() {}
void register_sched_kshell_v2_commands() {}
void register_env_kshell_v2_commands() {}
void register_proc_kshell_v2_commands() {}
void register_fs_kshell_v2_commands() {}

struct kshell_v2_help_t;
const kshell_v2_help_t* kshell_v2_help_lookup(const char*) { return nullptr; }
int vfs_kshell_view_init() { return -1; }
namespace kshell_cwd { void session_init() {} }
namespace kshell_env { void kshell_session_env_load() {} }
namespace uproc { const char* errno_name(int e) { return e == -EIO ? "EIO" : "E?"; } }
extern "C" void kthread_sleep_hres(uint64_t) {}

// （框架已补 kshell_v2::stats() 定义（src/kshell_v2/kshell_v2.cpp），测试内补桩已删除）

// ════════════════════════════════════════════════════════════════
// 极简断言
// ════════════════════════════════════════════════════════════════
static int g_pass = 0, g_fail = 0;
static const char* verdict(bool ok) { return ok ? "ok  " : "FAIL"; }
static void check(bool ok, const char* label)
{
    std::printf("[%s] %s\n", verdict(ok), label);
    if (ok) ++g_pass; else ++g_fail;
}

// ════════════════════════════════════════════════════════════════
// mock handler（记录被调用次数 + 往切片写业务日志）
// ════════════════════════════════════════════════════════════════
static int g_echo_calls   = 0;
static int g_danger_calls = 0;
static int g_boom_calls   = 0;

static int h_echo(const line_t* line, exec_log_slice& out)
{
    ++g_echo_calls;
    if (line->token_count >= 2)
        out.print(klog::level::INFO, "echo: %s", line->tokens[1].str);
    else
        out.print(klog::level::INFO, "echo:");
    return 0;
}

static int h_danger(const line_t* line, exec_log_slice& out)
{
    (void)line;
    ++g_danger_calls;
    out.print(klog::level::NOTICE, "DANGER EXECUTED");
    return 0;
}

static int h_boom(const line_t* line, exec_log_slice& out)
{
    (void)line;
    ++g_boom_calls;
    out.print(klog::level::ERROR, "boom failed");
    return -EIO;
}

// ════════════════════════════════════════════════════════════════
// mock 前端：脚本队列取行 / 队列控 confirm / emit 抓整片
// ════════════════════════════════════════════════════════════════
struct run_rec
{
    uint32_t seq;
    uint8_t  level;
    uint16_t len;
    char     body[256];
};

struct run_cap
{
    int     record_count;
    int     n_records;
    run_rec recs[16];
};

struct mock_front
{
    // 输入脚本
    const char* lines[32];
    int         n_lines;
    int         idx;

    // confirm 答队列
    bool conf[16];
    int  n_conf;
    int  cidx;

    // 抓到的 runs
    run_cap runs[32];
    int     n_runs;

    // 汇总所有记录 seq（跨 run 单调性检查）
    uint32_t seqs[128];
    int      n_seqs;
};

static void cap_visit(const exec_log_record* rec, void* ud)
{
    run_cap* r = (run_cap*)ud;
    if (r->n_records < 16)
    {
        run_rec& d = r->recs[r->n_records];
        d.seq   = rec->seq;
        d.level = rec->level;
        d.len   = rec->len;
        uint16_t k = 0;
        while (k < rec->len && k < sizeof(d.body) - 1) { d.body[k] = rec->body[k]; ++k; }
        d.body[k] = '\0';
    }
    ++r->n_records;
}

static int mock_get_line(void* ctx, char* buf, size_t cap)
{
    mock_front* f = (mock_front*)ctx;
    if (f->idx >= f->n_lines) return -1;            // 脚本耗尽 → 请求终止会话
    const char* s = f->lines[f->idx++];
    size_t n = std::strlen(s);
    if (n + 1 > cap) n = cap - 1;
    std::memcpy(buf, s, n);
    buf[n] = '\0';
    return (int)n;
}

static bool mock_confirm(void* ctx, const char* cmd_name)
{
    (void)cmd_name;
    mock_front* f = (mock_front*)ctx;
    if (f->cidx >= f->n_conf) return false;         // 无回答 → 拒绝
    return f->conf[f->cidx++];
}

static void mock_emit(void* ctx, const exec_log_slice* run)
{
    mock_front* f = (mock_front*)ctx;
    if (f->n_runs >= 32) return;
    run_cap& rc = f->runs[f->n_runs];
    rc.record_count = (int)run->record_count();
    rc.n_records    = 0;
    run->for_each(cap_visit, &rc);
    ++f->n_runs;
}

// 把某个 run 的全部记录 seq 追加进汇总（顺带做单调性）
static void harvest_seqs(mock_front& f, int run_i)
{
    run_cap& rc = f.runs[run_i];
    int upto = rc.n_records < 16 ? rc.n_records : 16;
    for (int i = 0; i < upto && f.n_seqs < 128; ++i)
        f.seqs[f.n_seqs++] = rc.recs[i].seq;
}

static bool body_is(const run_rec& r, const char* expect)
{
    size_t e = std::strlen(expect);
    return r.len == e && std::memcmp(r.body, expect, e) == 0;
}
static bool body_has(const run_rec& r, const char* needle)
{
    return std::strstr(r.body, needle) != nullptr;
}

// ════════════════════════════════════════════════════════════════
int main()
{
    std::printf("=== kshell_v2 framework integration test ===\n");

    // ── 1) 注册 mock 命令表（含 SAFE + DANGEROUS/need_confirm + 常失败）──
    static const kshell_v2_cmd_t g_mock_table[] = {
        {"echo",   "Echo argument",          h_echo,   command_risk_level_t::SAFE,      false},
        {"danger", "Dangerous demo command", h_danger, command_risk_level_t::DANGEROUS, true },
        {"boom",   "Always-failing command", h_boom,   command_risk_level_t::SAFE,      false},
    };
    const int reg = kshell_v2::command_register_table(g_mock_table, 3);
    check(reg == 0, "command_register_table 返回 0");

    // 重复注册应失败（名字唯一）
    const int dup = kshell_v2::command_register(&g_mock_table[0]);
    check(dup < 0, "重复注册同名命令 → 失败");

    // ── 2) 造 mock 前端 + 脚本 ──
    static mock_front f{};
    f.lines[0] = "help";
    f.lines[1] = "echo hello";
    f.lines[2] = "boom";
    f.lines[3] = "nope";              // unknown
    f.lines[4] = "danger";            // confirm=false → denied
    f.lines[5] = "danger";            // confirm=true  → executed
    f.lines[6] = "exit";
    f.lines[7] = "echo AFTER_EXIT";   // 不应被读取
    f.n_lines  = 8;
    f.conf[0] = false;
    f.conf[1] = true;
    f.n_conf  = 2;

    kshell_v2_frontend fe{};
    fe.in_ctx       = &f;
    fe.get_line     = mock_get_line;
    fe.confirm      = mock_confirm;
    fe.out_ctx      = &f;
    fe.emit_one_run = mock_emit;
    fe.name         = "mock";

    // ── 3) 驱动 main_loop（阻塞直到 exit / 脚本耗尽）──
    void* ret = kshell_v2::main_loop(&fe);
    check(ret == nullptr, "main_loop 正常返回 nullptr");

    // ════════════ 断言区 ════════════
    kshell_v2_stats st = kshell_v2::stats();

    std::printf("--- stats: lines_in=%llu run=%llu failed=%llu unknown=%llu "
                "parse_err=%llu denied=%llu sliced=%llu persisted=%llu runs=%llu ---\n",
                (unsigned long long)st.lines_in, (unsigned long long)st.commands_run,
                (unsigned long long)st.commands_failed, (unsigned long long)st.unknown_commands,
                (unsigned long long)st.parse_errors, (unsigned long long)st.denied,
                (unsigned long long)st.slices_committed, (unsigned long long)st.records_persisted,
                (unsigned long long)st.runs_emitted);

    check(st.lines_in == 7,           "lines_in == 7 (含 exit)");
    check(st.commands_run == 4,       "commands_run == 4 (help/echo/boom/danger-confirmed)");
    check(st.commands_failed == 1,    "commands_failed == 1 (boom)");
    check(st.unknown_commands == 1,   "unknown_commands == 1 (nope)");
    check(st.parse_errors == 0,       "parse_errors == 0");
    check(st.denied == 1,             "denied == 1 (danger confirm=false)");
    check(st.slices_committed == 8,   "slices_committed == 8");
    check(st.runs_emitted == 8,       "runs_emitted == 8");
    check(st.records_persisted == 17, "records_persisted == 17 (含每条命令审计行)");

    // handler 调用次数：denied 的 danger 不得执行 handler
    check(g_echo_calls   == 1, "echo handler 调用 1 次（AFTER_EXIT 未跑）");
    check(g_danger_calls == 1, "danger handler 只 1 次（denied 那次未执行）");
    check(g_boom_calls   == 1, "boom handler 调用 1 次");

    // ── emit 收到的 runs 序列 ──
    check(f.n_runs == 8, "emit 收到 8 个 run");

    // run0: help → 审计行 "[cmd] help" + 命令清单（header + 4 条命令）
    {
        run_cap& r = f.runs[0];
        check(r.record_count == 6, "run0(help).record_count == 6");
        check(r.n_records >= 2 && body_has(r.recs[0], "[cmd] help"),
              "run0 首条 = 命令审计行");
        check(r.n_records >= 2 && body_has(r.recs[1], "已注册命令"),
              "run0 次条 = 命令清单头");
        bool has_echo = false, has_danger = false;
        for (int i = 0; i < r.n_records && i < 16; ++i)
        {
            if (body_has(r.recs[i], "echo"))   has_echo = true;
            if (body_has(r.recs[i], "danger")) has_danger = true;
        }
        check(has_echo && has_danger, "run0 清单含 echo / danger");
    }
    // run1: echo → 审计行 + 记录 level/body/seq
    {
        run_cap& r = f.runs[1];
        check(r.record_count == 2 && r.n_records == 2, "run1(echo).record_count == 2");
        check(body_has(r.recs[0], "[cmd] echo hello"),   "run1 首条 = 命令审计行");
        check(r.recs[1].level == klog::level::INFO,      "run1 handler level == INFO");
        check(body_is(r.recs[1], "echo: hello"),         "run1 handler body == \"echo: hello\"");
        check(r.recs[1].len == std::strlen("echo: hello"), "run1 len 正确");
    }
    // run2: boom → 审计行 + handler ERROR + execute 错误行
    {
        run_cap& r = f.runs[2];
        check(r.record_count == 3, "run2(boom).record_count == 3");
        check(r.recs[1].level == klog::level::ERROR, "run2 handler level == ERROR");
        check(body_has(r.recs[1], "boom failed"),    "run2 handler body 含 boom");
        check(r.recs[2].level == klog::level::ERROR, "run2 errno 输出 level == ERROR");
        check(body_has(r.recs[2], "boom: EIO"),      "run2 errno 输出符号名 EIO");
    }
    // run3: unknown → 只有命令审计行（命令未命中）
    check(f.runs[3].record_count == 1 &&
          body_has(f.runs[3].recs[0], "[cmd] nope"), "run3(unknown) 仅审计行");
    // run4: danger denied 的提问 run（审计行 + WARNING）
    check(f.runs[4].record_count == 2, "run4(danger ask) 2 条");
    check(f.runs[4].recs[1].level == klog::level::WARNING, "run4 level == WARNING");
    check(body_has(f.runs[4].recs[1], "DANGEROUS"),        "run4 文案含 DANGEROUS");
    // run5: denied 后主循环 commit 的空 run
    check(f.runs[5].record_count == 0, "run5(denied 后) 空 run");
    // run6: danger confirmed 的提问 run（审计行 + WARNING）
    check(f.runs[6].record_count == 2 &&
          f.runs[6].recs[1].level == klog::level::WARNING, "run6(danger ask#2) WARNING");
    check(!body_has(f.runs[6].recs[1], "EXECUTED"), "run6 提问 run 不含执行结果");
    // run7: danger 执行结果
    check(f.runs[7].record_count == 1, "run7(danger exec) 1 条");
    check(body_is(f.runs[7].recs[0], "DANGER EXECUTED"), "run7 body == DANGER EXECUTED");

    // ── seq 单调且连续（与持久层同口径）──
    for (int i = 0; i < f.n_runs; ++i) harvest_seqs(f, i);
    check(f.n_seqs == 17, "共收集 17 条记录 seq");
    bool seq_ok = (f.n_seqs > 0 && f.seqs[0] == 1);
    for (int i = 1; i < f.n_seqs; ++i)
        if (f.seqs[i] != f.seqs[i - 1] + 1) seq_ok = false;
    check(seq_ok, "记录 seq 连续单调 (1..17)");

    std::printf("=== done: %d ok, %d fail ===\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
