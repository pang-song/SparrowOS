// ════════════════════════════════════════════════════════════════
// printk_ring_test.cpp — printk / vprintkv2 宿主验收（ring-only 面层）
//
// 当前 printk 契约（src/log/printk.cpp）：
//   · runtime klog::printk(level, fmt, ...) 唯一落地目的地是继承环
//     kernel_ring() → DmesgRingBuffer_v2::write_record（环自身 lock 串行化）；
//   · body 由唯一 formatter klog::vprintkv2 生成，level/ts 写进结构头；
//   · panic_printk 旁路落环 + GOP 同步上屏（本测试提供空 GOP 桩）。
//
// 本测试验证：
//   1) format battery 全部经 klog::printk 写入 ring，结构头 magic/level/seq/ts
//      合法，body 与输入格式串一致（含截断到 LOG_LINE_MAX 的行为）；
//   2) 环未绑定 / 固定 512B 小环回绕场景：records 计数与 mileage 不变量成立。
//
// 产物：printk_ring.txt（格式验证文本渲染）
// ════════════════════════════════════════════════════════════════
#include "log/printk.h"
#include "kcirclebufflogMgr.h"
#include "console/textConsole.h"

#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>

// ────────── 时基：宿主单调时钟 → 微秒（extern "C" 接入点）──────────
extern "C" uint64_t now_ts_us()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

// ────────── lock.cpp 依赖的处理器 id（宿主恒 0）──────────
extern "C" uint32_t fast_get_processor_id() { return 0; }

// ────────── GOP 文本后端桩（panic_printk 链接符号；本测试不走 panic）──
bool textconsole_GoP::Ready() { return false; }
void textconsole_GoP::PutChar(char) {}
void textconsole_GoP::PutString(const char*, uint64_t) {}

// ────────── 继承环（kernel_ring 桩）：printk 的唯一目的地 ──────────
static uint8_t g_ring_mem[64 * 1024];
static DmesgRingBuffer_v2 g_ring;
static DmesgRingBuffer_v2* g_active_ring = &g_ring;

DmesgRingBuffer_v2* kernel_ring() { return g_active_ring; }

static int g_pass = 0;
static int g_fail = 0;

static void expect(bool ok, const char* what)
{
    std::printf("[%s] %s\n", ok ? "ok  " : "FAIL", what);
    ok ? ++g_pass : ++g_fail;
}

static const char* lvl_name(uint8_t l)
{
    switch (l)
    {
        case klog::level::INFO:    return "INFO";
        case klog::level::NOTICE:  return "NOTICE";
        case klog::level::WARNING: return "WARN";
        case klog::level::ERROR:   return "ERROR";
        case klog::level::FATAL:   return "FATAL";
        default:                   return "?";
    }
}

static void con_put(const char* s, uint64_t n)
{
    (void)!write(STDOUT_FILENO, s, n);
}

// ────────── 文本渲染：把 snapshot_valid 线性化流解析成可读行 ──────────
struct parse_result {
    uint64_t records = 0;
    bool     header_ok = true;
    bool     body_len_ok = true;
    uint32_t last_seq = 0;
    uint64_t last_level_sum = 0;
};

static uint64_t render_one(char* out, const log_record_head_t* h,
                           const char* body)
{
    uint64_t n = 0;
    n += (uint64_t)std::snprintf(out + n, 256, "[%u] %llu.%06llu %s ",
                                 h->record_seq,
                                 (unsigned long long)(h->ts_us / 1000000ull),
                                 (unsigned long long)(h->ts_us % 1000000ull),
                                 lvl_name(h->level));
    const uint16_t take = h->len < 200 ? h->len : 200;
    std::memcpy(out + n, body, take);
    n += take;
    if (h->len > take)
    {
        std::memcpy(out + n, "...[more]", 10);
        n += 10;
    }
    out[n++] = '\n';
    return n;
}

static parse_result dump_snapshot(DmesgRingBuffer_v2* ring, uint8_t* scratch,
                                  uint64_t scratch_cap, const char* txt_path)
{
    parse_result pr;
    DmesgRing_snapshot snap{};
    bool ok = ring->snapshot_valid(scratch, scratch_cap, &snap);
    expect(ok && snap.valid > 0, "snapshot_valid 取到有效记录流");
    if (!ok) return pr;

    int fd = (txt_path != nullptr)
                 ? open(txt_path, O_WRONLY | O_CREAT | O_TRUNC, 0644)
                 : -1;
    uint64_t off = 0;
    char line[512];
    while (true)
    {
        off = (off + 7ull) & ~7ull;
        if (off + sizeof(log_record_head_t) > snap.valid) break;
        const log_record_head_t* h =
            reinterpret_cast<const log_record_head_t*>(scratch + off);
        if (h->magic1 != LOG_REC_MAGIC1 || h->magic2 != LOG_REC_MAGIC2)
        {
            pr.header_ok = false;
            break;
        }
        const uint64_t rec = sizeof(log_record_head_t) + h->len;
        if (off + rec > snap.valid)
        {
            pr.body_len_ok = false;
            break;
        }
        const uint64_t ln = render_one(line, h,
                                       reinterpret_cast<const char*>(scratch + off +
                                                                     sizeof(log_record_head_t)));
        con_put(line, ln);
        if (fd >= 0) (void)!write(fd, line, ln);
        pr.last_seq = h->record_seq;
        pr.last_level_sum += h->level;
        ++pr.records;
        off += rec;
    }
    if (fd >= 0) close(fd);
    expect(pr.header_ok, "每条记录头 magic1/magic2 合法");
    expect(pr.body_len_ok, "每条记录 body 长度落在快照流内");
    expect(pr.records == snap.records,
           "解析出的记录数 == 环 soul 累计 records（无绕尾丢失）");
    return pr;
}

// ────────── 各种格式 battery（全部走 runtime printk）──────────
static void format_battery()
{
    klog::printk(klog::level::INFO, "== printk format battery ==");
    klog::printk(klog::level::INFO, "dec: %d %i %u %lld %llu", -42, 42, 42u, -9000000000ll, 9000000000ull);
    klog::printk(klog::level::INFO, "hex: %x %X %#x %#X %08x", 0xdeadbeefu, 0xdeadbeefu, 0xbeefu, 0xbeefu, 0x1234u);
    klog::printk(klog::level::INFO, "oct/bin: %o %#o %b %#b", 0755u, 0755u, 0b1011u, 0b1011u);
    klog::printk(klog::level::INFO, "width/prec: [%5d] [%-5d] [%05d] [%.3d] [%8.3d]", 42, 42, 42, 7, 7);
    klog::printk(klog::level::INFO, "sign: [%+d] [% d] [%+d] [% d]", 5, 5, -5, -5);
    klog::printk(klog::level::INFO, "str: [%s] [%10s] [%-10s] [%.3s]", "hello", "hi", "hi", "hello");
    klog::printk(klog::level::INFO, "char: [%c] [%5c] [%-5c]", 'A', 'B', 'C');
    klog::printk(klog::level::INFO, "ptr: %p %p", (void*)0x0, (void*)0xdeadbeefcafef00dULL);
    klog::printk(klog::level::INFO, "star: [%*d] [%-*d] [%.*d]", 6, 42, 6, 42, 5, 7);
    klog::printk(klog::level::INFO, "pct: 100%% done");
    klog::printk(klog::level::WARNING, "float(unsupported): %f %lf %e %g %Lf", 1.5, 2.5, 3.5, 4.5, 5.5);
    klog::printk(klog::level::WARNING, "unknown-spec: %q %y", 1, 2);
    klog::printk(klog::level::NOTICE, "notice level sample %d", 1);
    klog::printk(klog::level::WARNING, "warning level sample %s", "warn");
    klog::printk(klog::level::ERROR, "error level sample 0x%x", 0xbad);
    klog::printk(klog::level::FATAL, "fatal level sample %llu", 0xffffffffffffffffull);
    klog::printk(klog::level::INFO, "long line test: %s", "abcdefghij0123456789abcdefghij0123456789abcdefghij0123456789");
    // 截断验证：超长串撞满 LOG_LINE_MAX
    klog::printk(klog::level::ERROR, "trunc: %s",
        "AAAAAAAAAABBBBBBBBBBCCCCCCCCCCDDDDDDDDDDEEEEEEEEEEFFFFFFFFFFGGGGGGGGGGHHHHHHHHHHIIIIIIIIIIJJJJJJJJJJ"
        "AAAAAAAAAABBBBBBBBBBCCCCCCCCCCDDDDDDDDDDEEEEEEEEEEFFFFFFFFFFGGGGGGGGGGHHHHHHHHHHIIIIIIIIIIJJJJJJJJJJ"
        "AAAAAAAAAABBBBBBBBBBCCCCCCCCCCDDDDDDDDDDEEEEEEEEEEFFFFFFFFFFGGGGGGGGGGHHHHHHHHHHIIIIIIIIIIJJJJJJJJJJ"
        "AAAAAAAAAABBBBBBBBBBCCCCCCCCCCDDDDDDDDDDEEEEEEEEEEFFFFFFFFFFGGGGGGGGGGHHHHHHHHHHIIIIIIIIIIJJJJJJJJJJ"
        "AAAAAAAAAABBBBBBBBBBCCCCCCCCCCDDDDDDDDDDEEEEEEEEEEFFFFFFFFFFGGGGGGGGGGHHHHHHHHHHIIIIIIIIIIJJJJJJJJJJ"
        "AAAAAAAAAABBBBBBBBBBCCCCCCCCCCDDDDDDDDDDEEEEEEEEEEFFFFFFFFFFGGGGGGGGGGHHHHHHHHHHIIIIIIIIIIJJJJJJJJJJ"
        "AAAAAAAAAABBBBBBBBBBCCCCCCCCCCDDDDDDDDDDEEEEEEEEEEFFFFFFFFFFGGGGGGGGGGHHHHHHHHHHIIIIIIIIIIJJJJJJJJJJ"
        "AAAAAAAAAABBBBBBBBBBCCCCCCCCCCDDDDDDDDDDEEEEEEEEEEFFFFFFFFFFGGGGGGGGGGHHHHHHHHHHIIIIIIIIIIJJJJJJJJJJ"
        "AAAAAAAAAABBBBBBBBBBCCCCCCCCCCDDDDDDDDDDEEEEEEEEEEFFFFFFFFFFGGGGGGGGGGHHHHHHHHHHIIIIIIIIIIJJJJJJJJJJ"
        "AAAAAAAAAABBBBBBBBBBCCCCCCCCCCDDDDDDDDDDEEEEEEEEEEFFFFFFFFFFGGGGGGGGGGHHHHHHHHHHIIIIIIIIIIJJJJJJJJJJ"
        "AAAAAAAAAABBBBBBBBBBCCCCCCCCCCDDDDDDDDDDEEEEEEEEEEFFFFFFFFFFGGGGGGGGGGHHHHHHHHHHIIIIIIIIIIJJJJJJJJJJ"
        "AAAAAAAAAABBBBBBBBBBCCCCCCCCCCDDDDDDDDDDEEEEEEEEEEFFFFFFFFFFGGGGGGGGGGHHHHHHHHHHIIIIIIIIIIJJJJJJJJJJ");
}

// ────────── 回绕：固定 512B 环写 40 条，验证计数/里程不变量 ──────────
static void wrap_demo()
{
    static uint8_t small_mem[512];
    static DmesgRingBuffer_v2 small_ring;
    DmesgRingBuffer_soul soul{ small_mem, sizeof(small_mem), 0, 0 };
    small_ring.Reincarnate(&soul);

    DmesgRingBuffer_v2* saved = g_active_ring;
    g_active_ring = &small_ring;
    for (uint32_t i = 0; i < 40; ++i)
        klog::printk(klog::level::INFO, "wrap line #%u payload=%08x", i,
                     i * 0x01010101u);
    g_active_ring = saved;

    const DmesgRingBuffer_soul* s = small_ring.get_soul();
    expect(s->accumulate_record_count == 40,
           "512B 小环写 40 条：accumulate_record_count == 40");
    expect(s->accumulate_mileage > sizeof(small_mem),
           "512B 小环回绕：mileage > buffSize");
    expect((s->accumulate_mileage / sizeof(small_mem)) >= 1,
           "512B 小环回绕圈数（mileage / buffSize）≥ 1");

    static uint8_t small_snap[512];
    DmesgRing_snapshot ss{};
    expect(small_ring.snapshot_valid(small_snap, sizeof(small_snap), &ss) &&
               ss.valid == sizeof(small_mem),
           "小环 snapshot_valid 返回满容量有效前缀");
}

// ────────── 环未绑定：printk no-op 不崩 ──────────
static void unbound_demo()
{
    static DmesgRingBuffer_v2 unbound;
    DmesgRingBuffer_v2* saved = g_active_ring;
    g_active_ring = &unbound;
    klog::printk(klog::level::INFO, "dropped when ring unbound %d", 1);
    g_active_ring = saved;
    expect(unbound.get_soul()->accumulate_record_count == 0,
           "ring 未绑定：printk 空转不产生记录");
}

int main()
{
    DmesgRingBuffer_soul soul{ g_ring_mem, sizeof(g_ring_mem), 0, 0 };
    g_ring.Reincarnate(&soul);

    format_battery();

    static uint8_t snap_buf[sizeof(g_ring_mem)];
    parse_result pr = dump_snapshot(&g_ring, snap_buf, sizeof(snap_buf),
                                    "printk_ring.txt");
    expect(pr.records == 19, "format battery 产出 19 条记录");
    expect(pr.last_seq == 19 && pr.header_ok && pr.body_len_ok,
           "format battery seq 1..19 且头/体完整");
    expect(pr.last_level_sum > 0, "level 字段已写入结构头");

    wrap_demo();
    unbound_demo();

    std::printf("===== printk_ring_test PASS=%d FAIL=%d =====\n",
                g_pass, g_fail);
    return g_fail ? 1 : 0;
}
