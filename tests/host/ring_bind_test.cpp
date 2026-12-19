// ════════════════════════════════════════════════════════════════
// ring_bind_test.cpp — 复现 init.elf 的真实路径：init_ring_bind → init_printk
// 目的：验证“传对 size”后 ring 生效（seq/ts 正确），防止链接器符号当值用的坑回归。
// ════════════════════════════════════════════════════════════════
#include "init/util/ring_log.h"
#include "init/util/printk.h"

#include <cstdio>
#include <cstring>
#include <ctime>

// 宿主真时钟（能真实就不造假）；ts 由 init_printk 调用点采样传入 write_record
extern "C" uint64_t now_ts_us()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

// init_printk 的 GOP 文本后端符号（测试不打开 GOP 开关，但需满足链接）
class init_textconsole {
public:
    static void PutChar(char);
    static void PutString(const char*, uint64_t);
};
void init_textconsole::PutChar(char) {}
void init_textconsole::PutString(const char*, uint64_t) {}

// ring_log.cpp 依赖 ksetmem_8（kernel OS_utils 提供；宿主给桩）
extern "C" void ksetmem_8(void* p, uint8_t v, uint64_t n)
{
    uint8_t* b = (uint8_t*)p;
    for (uint64_t i = 0; i < n; ++i) b[i] = v;
}

static char   g_uart[256];
static size_t g_ulen = 0;
extern "C" void polling_puts(const char* b, uint64_t n)
{
    for (uint64_t i = 0; i < n && g_ulen < sizeof(g_uart) - 1; ++i) g_uart[g_ulen++] = b[i];
    g_uart[g_ulen] = '\0';
}

static int g_pass = 0, g_fail = 0;
static void expect(bool ok, const char* what)
{
    std::printf("[%s] %s\n", ok ? "ok  " : "FAIL", what);
    ok ? ++g_pass : ++g_fail;
}
static uint64_t a8(uint64_t v) { return (v + 7ull) & ~7ull; }

int main()
{
    std::printf("===== ring_bind_test（init_ring_bind + init_printk）=====\n");

    static uint8_t ringbuf[4096];
    std::memset(ringbuf, 0xAA, sizeof(ringbuf));   // 脏数据：证明 bind 会清零且读侧走记录

    init_ring_bind(ringbuf, sizeof(ringbuf));      // ← 真实 size（非链接器符号）
    init_printk("alpha");
    init_printk("beta=%d", 7);

    const char* exp_body[] = { "[INIT] alpha", "[INIT] beta=7" };
    uint64_t    exp_ts[2] = {0, 0};          // 走链时捕获（真时钟，不造假值）
    const uint32_t exp_seq[] = { 1, 2 };

    uint64_t pos = 0; int idx = 0; bool ok = true;
    while (idx < 2)
    {
        pos = a8(pos);
        log_record_head_t h;
        std::memcpy(&h, ringbuf + pos, sizeof(h));
        if (h.magic1 != LOG_REC_MAGIC1 || h.magic2 != LOG_REC_MAGIC2) { ok = false; break; }
        if (h.record_seq != exp_seq[idx]) { ok = false; break; }
        // 真时钟断言：非零 + 单调
        if (h.ts_us == 0 || (idx > 0 && h.ts_us < exp_ts[0])) { ok = false; break; }
        exp_ts[idx] = h.ts_us;
        const char* body = (const char*)(ringbuf + pos + sizeof(h));
        if (h.len != std::strlen(exp_body[idx]) ||
            std::strncmp(body, exp_body[idx], h.len) != 0) { ok = false; break; }
        pos += sizeof(log_record_head_t) + h.len;
        ++idx;
    }
    expect(ok && idx == 2, "环生效：seq=1,2 / ts 非零单调 / body(含[INIT]) 全对");

    char want[96];
    std::snprintf(want, sizeof(want), "[%lu] [1] [INIT] alpha\r\n",
                  (unsigned long)exp_ts[0]);
    expect(std::strncmp(g_uart, want, std::strlen(want)) == 0,
           "UART 前缀复用环 ts/seq（[ts] [seq][INIT] body）");

    std::printf("===== PASS=%d FAIL=%d =====\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
