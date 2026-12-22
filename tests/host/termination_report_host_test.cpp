// termination_report_host_test.cpp — proc_report_termination 故障 kill 诊断字段回归
//
// WP 9B-O：验证 termination_record_t 的 kill_tag / kill_why 布局，以及
// proc_report_termination() 在 kind=fault 行尾追加 tag=%s why=%d(%s)，
// 同时保持既有字段顺序/名称与 kind=exited 行不变。
//
// 依赖：真实 src/user/proc_report.cpp + src/user/uproc.cpp + exec_log_slice.o
//       + vprintkv2.o；未测到的 dump/obs/time_bank 路径由本 TU 提供最小桩。

#include "Scheduler/process.h"
#include "user/proc_report.h"
#include "log/exec_log_slice.h"
#include "Scheduler/task_pool.h"
#include "arch/x86_64/Interrupt_system/exc_stats.h"
#include "user/user_obs.h"
#include "vfs/open.h"
#include "vfs/file.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

// ── exec_log_slice 外部符号（宿主真时钟 + 单核 id）──
#include <ctime>
extern "C" uint64_t now_ts_us()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}
extern "C" uint32_t fast_get_processor_id() { return 0; }

// ── exec_log_slice 私有 ctor：以同名 friend 类扮演所有者 ──
class kshell_v2_session {
public:
    static exec_log_slice* make() { return new exec_log_slice(); }
    static void destroy(exec_log_slice* s) { delete s; }
};

// ── proc_report.cpp 其余路径的链接桩（本测试不触达）──
namespace excstats {
const char* vector_name(uint8_t vec) { return (vec == 14) ? "PF" : "?"; }
}  // namespace excstats

task* task_pool::get_by_tid(uint64_t, int& rc) { rc = -ESRCH; return nullptr; }
int task_pool::time_bank(uint64_t, task_time_bank_t*) { return -ESRCH; }
uint64_t task::get_tid() const { return 0; }
task_state_t task::get_state() { return task_state_t::init; }
spinlock_interrupt_about_guard::spinlock_interrupt_about_guard(spinlock_cpp_t& lock)
    : lock_ref(lock), flag{} {}
spinlock_interrupt_about_guard::~spinlock_interrupt_about_guard() {}

int vfs_open(vfs_view_t*, const vfs_path_at_t&, const vfs_open_opts&, file_t** out)
{
    if (out != nullptr) *out = nullptr;
    return -ENOENT;
}
int64_t vfs_read(file_t*, void*, uint64_t) { return 0; }
void vfs_file_put(file_t*) {}

// ── 断言工具 ──
static int g_pass = 0, g_fail = 0;
static void check(bool ok, const char* label)
{
    std::printf("[%s] %s\n", ok ? "ok  " : "FAIL", label);
    if (ok) ++g_pass; else ++g_fail;
}

static char g_body[512];
static uint32_t g_records = 0;
static void cap_visit(const exec_log_record* rec, void*)
{
    ++g_records;
    const uint16_t n = rec->len < sizeof(g_body) - 1 ? rec->len : sizeof(g_body) - 1;
    std::memcpy(g_body, rec->body, n);
    g_body[n] = '\0';
}

static void report_line(exec_log_slice& s, uint64_t tid, const process* p)
{
    g_records = 0;
    g_body[0] = '\0';
    proc_report_termination(s, "wait", tid, p);
    s.for_each(cap_visit, nullptr);
}

int main()
{
    std::printf("=== termination_report host test ===\n");

    // 1) 布局：新增字段接在原 24 字节之后，整体 40 字节、8 字节对齐。
    static_assert(offsetof(termination_record_t, kind) == 0, "kind offset");
    static_assert(offsetof(termination_record_t, vector) == 1, "vector offset");
    static_assert(offsetof(termination_record_t, errcode) == 4, "errcode offset");
    static_assert(offsetof(termination_record_t, address) == 8, "address offset");
    static_assert(offsetof(termination_record_t, rip) == 16, "rip offset");
    static_assert(offsetof(termination_record_t, kill_tag) == 24, "kill_tag offset");
    static_assert(offsetof(termination_record_t, kill_why) == 32, "kill_why offset");
    static_assert(sizeof(termination_record_t) == 40, "record size");
    check(true, "termination_record_t layout/offsets");

    exec_log_slice* s = kshell_v2_session::make();

    // 2) fault + ummu 补页失败：tag/why 追加在既有字段之后
    process p{};
    p.exit_status = 142;
    p.termination.kind = (uint8_t)termination_kind_t::fault;
    p.termination.vector = 14;
    p.termination.errcode = 0x4;
    p.termination.address = 0x1234;
    p.termination.rip = 0x401000;
    p.termination.kill_tag = "PF-user";
    p.termination.kill_why = -EIO;

    report_line(*s, 8, &p);
    const char* want1 =
        "[wait] termination tid=8 kind=fault vec=14(PF) err=0x4 "
        "addr=0x1234 rip=0x401000 status=142 tag=PF-user why=-5(EIO)\n";
    check(g_records == 1 && std::strcmp(g_body, want1) == 0,
          "fault line: tag/why appended (PF-user/-EIO)");
    if (std::strcmp(g_body, want1) != 0) std::printf("  got: %s\n", g_body);

    // 3) PF-retry 三振：tag=PF-retry why=-EIO
    p.termination.kill_tag = "PF-retry";
    p.termination.kill_why = -EIO;
    report_line(*s, 8, &p);
    check(std::strstr(g_body, " tag=PF-retry why=-5(EIO)") != nullptr,
          "fault line: PF-retry/-EIO");

    // 4) 未记录 tag/why 的旧记录：兼容占位，不崩不吞字段
    p.termination.kill_tag = nullptr;
    p.termination.kill_why = 0;
    report_line(*s, 8, &p);
    check(std::strstr(g_body,
                      "addr=0x1234 rip=0x401000 status=142 tag=- why=0(-)") != nullptr,
          "fault line: null tag/0 why fallback");

    // 5) exited 行保持原格式（不追加 tag/why）
    process e{};
    e.exit_status = 7;
    e.termination.kind = (uint8_t)termination_kind_t::exited;
    report_line(*s, 9, &e);
    const char* want2 = "[wait] termination tid=9 kind=exited status=7\n";
    check(std::strcmp(g_body, want2) == 0, "exited line unchanged");
    if (std::strcmp(g_body, want2) != 0)
        std::printf("  got: %s\n", g_body);

    kshell_v2_session::destroy(s);
    std::printf("=== termination_report host test: pass=%d fail=%d ===\n",
                g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
