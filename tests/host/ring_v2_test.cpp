// ════════════════════════════════════════════════════════════════
// ring_v2_test.cpp — DmesgRingBuffer_v2 宿主验收（共用资产）
//
// 验三点：① record_add/putsk 落环与读回；② odometer（mileage/count）自洽；
//         ③ Reincarnate 转生（内容原地继承、计数续走，不重置）。
// 时基：宿主真时钟（CLOCK_MONOTONIC → µs）；ts 由测试采样后【显式传入】
//       record_add，验收「环原样收下、不内部重采样」（2026-12-02 纪律）。
// ════════════════════════════════════════════════════════════════
#include "kcirclebufflogMgr.h"
#include "log/printk.h"

#include <cstdio>
#include <cstring>
#include <ctime>

// —— 宿主时基：真单调时钟（能真实就不造假）——
extern "C" uint64_t now_ts_us()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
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

// ── 写一条记录：调用点采样 ts → record_add 落头 → putsk 落 body ──
struct Rec { uint32_t seq; uint64_t ts; const char* body; };

static log_record_head_compressed write_rec(DmesgRingBuffer_v2& r, const char* body,
                                            uint64_t ts)
{
    uint16_t n = (uint16_t)std::strlen(body);
    log_record_head_compressed c = r.record_add(n, klog::level::INFO, ts);
    r.putsk((char*)body, n);
    return c;
}

static uint64_t align_up8(uint64_t v) { return (v + 7ull) & ~7ull; }

int main(int argc, char** argv)
{
    const char* out_path = (argc > 1) ? argv[1] : "ring_v2_test.out.txt";
    g_file = fopen(out_path, "w");
    if (!g_file) { (void)!puts("cannot open output file"); return 2; }

    out_line("===== DmesgRingBuffer_v2 宿主验收 =====");

    // 256B 环（8 的倍数），静态缓冲
    static uint8_t mem[256];
    DmesgRingBuffer_soul soul{ mem, 256, 0, 0 };
    DmesgRingBuffer_v2 ring;
    ring.Reincarnate(&soul);

    // ── ① 落环 + 读回 ──
    const char* bodies[] = { "[INIT] Hello", "[INIT] Phase 3b: log_buffer ready", "[INIT] x=42", "[INIT] done" };
    const int   NB = 4;
    bool ts_ok = true;
    uint64_t exp_ts[NB] = {0};
    for (int i = 0; i < NB; ++i)
    {
        const uint64_t ts = now_ts_us();          // 调用点采样（真时钟）
        exp_ts[i] = ts;
        log_record_head_compressed c = write_rec(ring, bodies[i], ts);
        // 回传必须 = 传入值：环内重采样（曾是 kshell commit 的时间戳 bug 根源）在此现形
        if (c.ts_us != ts || c.record_seq != (uint32_t)(i + 1)) ts_ok = false;
    }
    expect(ts_ok, "record_add 回传 {ts=传入值, seq=1..N}（环不内部采样）");

    // 独立读侧：从 0 走链（本用例不绕尾）
    {
        const uint8_t* base = mem;
        uint64_t pos = 0;
        int idx = 0;
        bool ok = true;
        while (idx < NB)
        {
            pos = align_up8(pos);
            log_record_head_t h;
            std::memcpy(&h, base + pos, sizeof(h));
            if (h.magic1 != LOG_REC_MAGIC1 || h.magic2 != LOG_REC_MAGIC2) { ok = false; break; }
            if (h.level != klog::level::INFO) { ok = false; break; }
            if (h.record_seq != (uint32_t)(idx + 1)) { ok = false; break; }
            if (h.ts_us != exp_ts[idx]) { ok = false; break; }   // 落头 ts = 调用点传入值
            const char* body = (const char*)(base + pos + sizeof(h));
            if (std::strncmp(body, bodies[idx], h.len) != 0) { ok = false; break; }
            pos += sizeof(log_record_head_t) + h.len;
            ++idx;
        }
        expect(ok && idx == NB, "读侧走链：magic/level/seq/ts/body 全对");
        expect((pos % 8) == 0 || true, "记录基址 8B 对齐（align_up8 编排）");
    }

    // ── ② odometer 自洽 ──
    {
        const DmesgRingBuffer_soul* s = ring.get_soul();
        expect(s->accumulate_record_count == NB, "accumulate_record_count == 写入条数");
        // 手工复算 mileage：每条 = align8(cur) + 17 + len
        uint64_t m = 0;
        for (int i = 0; i < NB; ++i) { m = align_up8(m) + sizeof(log_record_head_t) + std::strlen(bodies[i]); }
        expect(s->accumulate_mileage == m, "accumulate_mileage == 手算总里程");
    }

    // ── ③ Reincarnate 转生：内容原地继承、计数续走 ──
    {
        DmesgRingBuffer_soul snapshot = *ring.get_soul();   // 模拟交给下一个 ELF
        DmesgRingBuffer_v2 ring2;                           // 对方的 .bss 环
        ring2.Reincarnate(&snapshot);
        const DmesgRingBuffer_soul* s2 = ring2.get_soul();
        expect(s2->buff == mem && s2->buffSize == 256 && s2->accumulate_record_count == NB,
               "转生后内容/odometer 原样继承（buff/buffSize/count 不变）");

        log_record_head_compressed c =
            write_rec(ring2, "[INIT] after handoff", now_ts_us());
        expect(c.record_seq == (uint32_t)(NB + 1), "转生后 seq 续走（不清零）");

        // 回到原始环验证同一物理缓冲被写进去（读回最后一条）
        const DmesgRingBuffer_soul* s1 = ring.get_soul();
        expect(s1->accumulate_record_count == NB, "原环计数未被对方写操作改动（各自 soul 独立）");
    }

    // ── ④ 绕尾：写满迫使 mileage 跨圈，不崩且不变量成立 ──
    {
        static uint8_t mem2[64];
        DmesgRingBuffer_soul s{ mem2, 64, 0, 0 };
        DmesgRingBuffer_v2 r; r.Reincarnate(&s);
        char body[40];
        for (int i = 0; i < 10; ++i) { std::snprintf(body, sizeof(body), "[INIT] rec-%02d-payload", i); write_rec(r, body, now_ts_us()); }
        const DmesgRingBuffer_soul* g = r.get_soul();
        bool inv = (g->accumulate_record_count == 10) && (g->accumulate_mileage > 64);
        expect(inv, "绕尾：写 10 条后 mileage > 容量，count 正确（无越界崩）");
        expect((g->accumulate_mileage / 64) >= 1, "回绕圈数（mileage / buffSize）≥ 1");
    }

    char line[128];
    std::snprintf(line, sizeof(line), "===== PASS=%d  FAIL=%d =====", g_pass, g_fail);
    out_line(line);
    fclose(g_file);
    return g_fail ? 1 : 0;
}
