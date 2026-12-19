// ════════════════════════════════════════════════════════════════
// init_printk_test.cpp — init_printk 宿主验收
//
// 按约定：
//   · soul 的内存 buffer 来自【mmap 的一个文件】（落到磁盘可见）；
//   · now_ts_us 由本测试【自行实现】（宿主 CLOCK_MONOTONIC 真时钟），
//     验收「ts 真的被记录头收下且单调」（不造假值、不精确相等断言）。
// 验证：init.elf 统一加 "[INIT] " → vprintkv2 body → write_record 落环 → 读侧走链。
// ════════════════════════════════════════════════════════════════
#include "init/util/printk.h"
#include "log/printk.h"
#include "init/util/ring_log.h"
#include "init/util/textConsole.h"   // init_textconsole（GOP 后端桩的符号来源）

#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>

// ── 宿主时基：真单调时钟（能真实就不造假）──
extern "C" uint64_t now_ts_us()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

// ── ring_log 实例（本测试自带定义；不链 init 的 ring_log.cpp）──
DmesgRingBuffer_v2 ring_log;

// ── UART 文本后端桩（INIT_LOG_UART=1）：init_printk 直接调三端共用的
//    serial_module::polling_puts，这里就地捕获实际发出字节 ──
static char   g_uart[512];
static size_t g_uart_len = 0;
extern "C" void polling_puts(const char* buf, uint64_t len)
{
    for (uint64_t i = 0; i < len && g_uart_len < sizeof(g_uart) - 1; ++i)
        g_uart[g_uart_len++] = buf[i];
    g_uart[g_uart_len] = '\0';
}

// ── GOP 文本后端桩（运行期开关 init.log.gop）：init_printk 无条件引用这两个
//    符号，本测试就地捕获，验证两条腿互不影响 ──
static char   g_gop[1024];
static size_t g_gop_len = 0;
void init_textconsole::PutChar(char ch)
{
    if (g_gop_len < sizeof(g_gop) - 1) { g_gop[g_gop_len++] = ch; g_gop[g_gop_len] = '\0'; }
}
void init_textconsole::PutString(const char* s, uint64_t len)
{
    for (uint64_t i = 0; i < len && g_gop_len < sizeof(g_gop) - 1; ++i)
        g_gop[g_gop_len++] = s[i];
    g_gop[g_gop_len] = '\0';
}

static int   g_pass = 0, g_fail = 0;
static FILE* g_file = 0;

static void out_line(const char* s)
{
    if (g_file) { fputs(s, g_file); fputc('\n', g_file); }
    (void)!puts(s);
}
static const char* verdict(bool ok) { return ok ? "ok  " : "FAIL"; }
static void expect(bool ok, const char* what)
{
    char line[256];
    std::snprintf(line, sizeof(line), "[%s] %s", verdict(ok), what);
    out_line(line);
    ok ? ++g_pass : ++g_fail;
}
static uint64_t align_up8(uint64_t v) { return (v + 7ull) & ~7ull; }

// 二进制安全子串查找（head 里有 NUL，不能 strstr）
static bool contains(const char* hay, size_t n, const char* needle)
{
    size_t m = std::strlen(needle);
    if (m == 0 || n < m) return false;
    for (size_t i = 0; i + m <= n; ++i)
        if (std::memcmp(hay + i, needle, m) == 0) return true;
    return false;
}

int main(int argc, char** argv)
{
    const char* out_path  = (argc > 1) ? argv[1] : "init_printk_test.out.txt";
    const char* ring_path = (argc > 2) ? argv[2] : "init_printk_ring.bin";
    g_file = fopen(out_path, "w");
    if (!g_file) { (void)!puts("cannot open output file"); return 2; }

    out_line("===== init_printk 宿主验收（mmap 文件当 ring buffer / 宿主真时钟 now_ts_us）=====");

    // ── mmap 文件作为 soul 的 buff ──
    const uint64_t CAP = 4096;
    int fd = open(ring_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || ftruncate(fd, (off_t)CAP) != 0) { out_line("mmap setup FAIL"); return 2; }
    uint8_t* base = (uint8_t*)mmap(nullptr, CAP, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) { out_line("mmap FAIL"); return 2; }
    std::memset(base, 0, CAP);

    DmesgRingBuffer_soul soul{ base, CAP, 0, 0 };
    ring_log.Reincarnate(&soul);

    // ── 调用 init_printk（调用点【不写】[INIT]）──
    struct Exp { const char* text; };
    init_printk("Hello");
    init_printk("Phase 3b: log_buffer ready");
    init_printk("x=%d y=0x%x", 42, 0xdead);
    const char* expect_bodies[] = {
        "[INIT] Hello",
        "[INIT] Phase 3b: log_buffer ready",
        "[INIT] x=42 y=0xdead",
    };
    const int N = 3;

    out_line("-- 读侧走链（mmap 缓冲）--");
    uint64_t ts0 = 0;   // 首条记录的真 ts，供 UART 前缀复用断言
    {
        uint64_t pos = 0;
        int idx = 0;
        bool ok = true;
        uint64_t ts_prev = 0;
        while (idx < N)
        {
            pos = align_up8(pos);
            log_record_head_t h;
            std::memcpy(&h, base + pos, sizeof(h));
            if (h.magic1 != LOG_REC_MAGIC1 || h.magic2 != LOG_REC_MAGIC2) { ok = false; break; }
            if (h.level != klog::level::INFO) { ok = false; break; }
            if (h.record_seq != (uint32_t)(idx + 1)) { ok = false; break; }
            // 真时钟：非零 + 单调（不精确相等造假值）
            if (h.ts_us == 0 || (idx > 0 && h.ts_us < ts_prev)) { ok = false; break; }
            if (idx == 0) ts0 = h.ts_us;
            ts_prev = h.ts_us;
            const char* body = (const char*)(base + pos + sizeof(h));
            if (h.len != std::strlen(expect_bodies[idx]) ||
                std::strncmp(body, expect_bodies[idx], h.len) != 0) { ok = false; break; }
            pos += sizeof(log_record_head_t) + h.len;
            ++idx;
        }
        expect(ok && idx == N, "走链：magic/level/seq/ts(非零单调)/body 全对（[INIT] 由函数加）");
    }

    expect(ring_log.get_soul()->accumulate_record_count == (uint64_t)N, "accumulate_record_count == 调用次数");
    expect(ring_log.get_soul()->buff == base, "soul.buff 指向 mmap 文件映射");

    out_line("-- 文本后端（宏 INIT_LOG_UART=1）--");
    {
        char want[96];
        std::snprintf(want, sizeof(want), "[%lu] [1] [INIT] Hello\r\n",
                      (unsigned long)ts0);
        bool ok = std::strncmp(g_uart, want, std::strlen(want)) == 0;
        expect(ok, "UART 首行 = \"[ts] [seq][INIT] body\"（前缀复用环回传 ts/seq）");
        if (!ok) { out_line(g_uart); }
    }

    out_line("-- init.uart 闸门（运行期关断 / 恢复）--");
    {
        const size_t uart_before = g_uart_len;
        const uint64_t rec_before = ring_log.get_soul()->accumulate_record_count;

        init_printk_set_uart(false);
        expect(init_printk_uart_enabled() == false, "置 0 后读回 false");
        init_printk("uart gate off");
        expect(g_uart_len == uart_before, "关断期间 UART 一个字节都没发（GOP 独立）");
        expect(ring_log.get_soul()->accumulate_record_count == rec_before + 1,
               "关断期间仍然照常落环（leave_with_log 不受影响）");

        init_printk_set_uart(true);
        expect(init_printk_uart_enabled() == true, "恢复后读回 true");
        init_printk("uart gate on");
        expect(contains(g_uart, g_uart_len, "[INIT] uart gate on"),
               "恢复后重新上线到 UART");

        // 两条腿互相独立：UART 关着时 GOP 照样能收（实体机上就是这么跑的）
        const bool gop_prev = init_printk_gop_enabled();
        const size_t gop_before = g_gop_len;
        init_printk_set_uart(false);
        init_printk_set_gop(true);
        init_printk("gop only");
        expect(contains(g_gop, g_gop_len, "[INIT] gop only") && g_gop_len > gop_before,
               "UART 关断期间 GOP 独立放行（两腿互不影响）");
        init_printk_set_gop(gop_prev);
        init_printk_set_uart(true);
    }

    out_line("-- mmap 落盘可见性 --");
    {
        std::memset(base, 0, 0);                 // no-op，仅为强调是同一映射
        (void)msync(base, CAP, MS_SYNC);
        FILE* rf = fopen(ring_path, "rb");
        char raw[256]; std::memset(raw, 0, sizeof(raw));
        size_t got = 0;
        if (rf) { got = fread(raw, 1, sizeof(raw) - 1, rf); fclose(rf); }
        bool has = contains(raw, got, "[INIT] Hello");
        expect(has, "文件落盘：可见 \"[INIT] Hello\" 文本");
    }

    char line[128];
    std::snprintf(line, sizeof(line), "===== PASS=%d  FAIL=%d =====", g_pass, g_fail);
    out_line(line);

    munmap(base, CAP);
    close(fd);
    fclose(g_file);
    return g_fail ? 1 : 0;
}
