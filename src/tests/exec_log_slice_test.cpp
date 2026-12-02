// ════════════════════════════════════════════════════════════════
// exec_log_slice_test.cpp — kshell_v2 业务日志切片：宿主【发烟测试】
//
// 验证三条主路径（不碰任何内核设施）：
//   1) 写：print 后，只读遍历（record_count/for_each）能拿到正确的
//      seq / ts / level / body，且单链顺序正确；
//   2) reset：清空链表、以新基准续号；
//   3) 单条截断：超 LOG_LINE_MAX 时行尾补 "...[truncated]"（无静默失真）。
//
// 角色说明：exec_log_slice 的 ctor/dtor/reset 为 private，仅 friend 可见；
//   故本测试以同名类 kshell_v2_session 扮演【所有者】。读侧走【公开】遍历接口。
//
// 依赖：../utils/exec_log_slice.o + ../utils/vprintkv2.o；本 TU 提供 now_ts_us()。
// ════════════════════════════════════════════════════════════════
#include "log/exec_log_slice.h"

#include <cstdio>
#include <cstring>
#include <cstdint>

// ── 外部符号桩：宿主真时钟（CLOCK_MONOTONIC → µs；能真实就不造假） ──
#include <ctime>
extern "C" uint64_t now_ts_us()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}
extern "C" uint32_t fast_get_processor_id() { return 0; }

// ── 所有者角色（= 头文件里的 friend）。仅此可触达 ctor/dtor/reset。──
class kshell_v2_session
{
public:
    static exec_log_slice* make()                     { return new exec_log_slice(); }
    static void            destroy(exec_log_slice* s) { delete s; }
    static void            reset(exec_log_slice& s, uint64_t base) { s.reset(base); }
};

// ── 遍历收集器：把 for_each 过的记录存下来（body 拷成 NUL 结尾便于比对/打印）──
struct cap_t
{
    uint32_t n;
    struct rec { uint32_t seq; uint64_t ts; uint8_t level; uint16_t len; char body[64]; } r[8];
};
static void cap_visit(const exec_log_record* rec, void* ud)
{
    cap_t* c = (cap_t*)ud;
    if (c->n < 8)
    {
        auto& d = c->r[c->n];
        d.seq = rec->seq; d.ts = rec->ts_us; d.level = rec->level; d.len = rec->len;
        uint16_t k = 0;
        while (k < rec->len && k < sizeof(d.body) - 1) { d.body[k] = rec->body[k]; ++k; }
        d.body[k] = '\0';
    }
    c->n++;
}

// ── 极简断言 ──
static int g_pass = 0, g_fail = 0;
static const char* verdict(bool ok) { return ok ? "ok  " : "FAIL"; }

static void check(bool ok, const char* label)
{
    std::printf("[%s] %s\n", verdict(ok), label);
    if (ok) ++g_pass; else ++g_fail;
}

// 按【len】比对 body（node body 不保证 NUL 结尾），并把 got 以 NUL 结尾形式打印。
static void check_body(bool ok, const char* label, const char* body, uint16_t len, const char* expect)
{
    char got[128];
    uint16_t k = 0;
    if (body) while (k < len && k < sizeof(got) - 1) { got[k] = body[k]; ++k; }
    got[k] = '\0';
    std::printf("[%s] %-30s got=\"%s\" (len=%u)\n", verdict(ok), label, got, (unsigned)len);
    if (!ok) std::printf("        expect=\"%s\"\n", expect);
    if (ok) ++g_pass; else ++g_fail;
}

static bool body_is(const char* body, uint16_t len, const char* expect)
{
    size_t e = std::strlen(expect);
    return body && len == e && std::memcmp(body, expect, e) == 0;
}

// ── 截断专用 visitor（直接读 rec->body，仅在回调内存活）──
static uint16_t g_trunc_len = 0;
static bool     g_trunc_tail_ok = false;
static void trunc_visit(const exec_log_record* rec, void* ud)
{
    (void)ud;
    static const char MK[] = "...[truncated]";
    const size_t ml = sizeof(MK) - 1;
    g_trunc_len     = rec->len;
    g_trunc_tail_ok = (rec->len >= ml) && (std::memcmp(rec->body + rec->len - ml, MK, ml) == 0);
}

int main()
{
    std::printf("=== exec_log_slice smoke test ===\n");

    exec_log_slice* s = kshell_v2_session::make();
    kshell_v2_session::reset(*s, 100);   // 继承持久层条目计数 = 100

    s->print(klog::level::INFO,    "hello %d", 42);
    s->print(klog::level::WARNING, "x=%s", "yz");
    s->print(klog::level::ERROR,   "done");

    // 1) 只读遍历：条数 / 顺序 / 字段
    check(s->record_count() == 3, "record_count == 3");

    cap_t cap{};
    s->for_each(cap_visit, &cap);
    check(cap.n == 3, "for_each -> 3 recs");
    check(cap.r[0].seq == 101 && cap.r[1].seq == 102 && cap.r[2].seq == 103, "seq = base+1..base+3");
    check(cap.r[0].ts != 0 &&
          cap.r[1].ts >= cap.r[0].ts &&
          cap.r[2].ts >= cap.r[1].ts, "ts 逐条取用 now_ts_us()（真时钟，非零且单调）");
    check(cap.r[0].level == klog::level::INFO &&
          cap.r[1].level == klog::level::WARNING &&
          cap.r[2].level == klog::level::ERROR, "level 透传");
    check_body(body_is(cap.r[0].body, cap.r[0].len, "hello 42"), "rec0 body", cap.r[0].body, cap.r[0].len, "hello 42");
    check_body(body_is(cap.r[1].body, cap.r[1].len, "x=yz"),     "rec1 body", cap.r[1].body, cap.r[1].len, "x=yz");
    check_body(body_is(cap.r[2].body, cap.r[2].len, "done"),     "rec2 body", cap.r[2].body, cap.r[2].len, "done");

    // 2) reset：清空 + 换基准续号
    kshell_v2_session::reset(*s, 500);
    check(s->record_count() == 0, "reset -> record_count == 0");
    s->print(klog::level::NOTICE, "after-reset");
    cap_t cap2{};
    s->for_each(cap_visit, &cap2);
    check(cap2.n == 1 && cap2.r[0].seq == 501, "seq 续 base=500 -> 501");
    check_body(body_is(cap2.r[0].body, cap2.r[0].len, "after-reset"), "body after reset",
               cap2.r[0].body, cap2.r[0].len, "after-reset");

    // 3) 单条截断：>LOG_LINE_MAX 时行尾补 "...[truncated]"
    static char big[2048];
    std::memset(big, 'A', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    s->print(klog::level::INFO, "%s", big);

    g_trunc_len = 0; g_trunc_tail_ok = false;
    s->for_each(trunc_visit, nullptr);
    check(g_trunc_len == klog::LOG_LINE_MAX - 1, "truncated rec len == LOG_LINE_MAX-1");
    check(g_trunc_tail_ok, "truncated rec 行尾标记");

    kshell_v2_session::destroy(s);

    std::printf("=== done: %d ok, %d fail ===\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
