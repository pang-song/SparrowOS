/**
 * spdb_memdump_host.cpp — SpDB 流 04 引擎的宿主闭环测试
 *
 * 被测：`../utils/spdb_memdump.cpp`（与 kernel.elf 同一份源）。
 * 假接收端实现线格式（probe/meta/data/checkpoint/end），把 payload 按 PA
 * 落到镜像里，并在 ACK 里报告 cum + 64 位 SACK。两个用例：
 *   ./spdb_memdump_host       干净链路：镜像逐字节比对 + note 字节数对账
 *   ./spdb_memdump_host d     故意丢 seq=0：验证重传路径与幂等写
 *
 * 不含机器事实；时间/日志全部是本地桩。
 */
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdint>
#include <deque>
#include <vector>

#include "util/spdb_memdump.h"

namespace md = spdb::md;

static constexpr uint32_t kEth = 14;
static constexpr uint64_t kWinBytes = 2ull * 1024 * 1024;
static constexpr uint64_t kSegABase = 0x1000;
static constexpr uint64_t kSegASize = 0x40000;
static constexpr uint64_t kSegBBase = 0x50000;
static constexpr uint64_t kSegBSize = 0x10000;

struct fake_rx {
    std::vector<uint8_t> mem;      // "physical" source
    std::vector<uint8_t> out;      // received image, indexed by PA
    std::vector<uint8_t> got;      // per-seq received flag
    std::deque<std::vector<uint8_t>> ctlq;
    uint32_t session = 0;
    uint32_t last_seq = 0;
    uint64_t bytes = 0;
    uint32_t frames = 0;
    bool drop_first_data = false;
    bool dropped = false;
    md::note note{};
    std::vector<md::memseg> segs;
    std::vector<md::kseg> ksegs;
};

static fake_rx g_rx;
static uint64_t g_now = 1000;

static void put_eth(uint8_t* f, const uint8_t* src) {
    static const uint8_t dst[6] = {0x02,0,0,0,0,2};
    static const uint8_t zero[6] = {0};
    if (src == nullptr) src = zero;
    for (int i=0;i<6;i++) f[i]=dst[i];
    for (int i=0;i<6;i++) f[6+i]=src[i];
    f[12]=0x88; f[13]=0xB5;
}

static void enqueue(uint8_t* frame, uint32_t len) {
    if (len < 60) { memset(frame+len,0,60-len); len=60; }
    g_rx.ctlq.emplace_back(frame, frame+len);
}

static void reply_probe_ack(const md::probe& p) {
    uint8_t f[64] = {};
    put_eth(f, nullptr);
    auto* a = reinterpret_cast<md::probe_ack*>(f + kEth);
    a->h = p.h; a->h.op = (uint8_t)md::op::probe_ack;
    a->h.hdr_bytes = sizeof(md::probe_ack);
    a->nonce = p.nonce;
    a->mtu = 9000; a->burst = 16; a->status = (uint32_t)md::status::ok;
    enqueue(f, kEth + sizeof(md::probe_ack));
}

static void reply_meta_ack(const md::meta& m) {
    uint8_t f[64] = {};
    put_eth(f, nullptr);
    auto* a = reinterpret_cast<md::meta_ack*>(f + kEth);
    a->h = m.h; a->h.op = (uint8_t)md::op::meta_ack;
    a->h.hdr_bytes = sizeof(md::meta_ack);
    a->kind = m.kind; a->index = m.index; a->status = (uint32_t)md::status::ok;
    enqueue(f, kEth + sizeof(md::meta_ack));
}

static bool seg_contains(uint64_t pa, uint32_t len) {
    for (const auto& s : g_rx.segs)
        if (pa >= s.pa && pa + len <= s.pa + s.bytes) return true;
    return false;
}

static uint32_t first_missing() {
    for (uint32_t i = 0; i <= g_rx.last_seq; ++i)
        if (i >= g_rx.got.size() || g_rx.got[i] == 0) return i;
    return g_rx.last_seq + 1;
}

static void reply_ack() {
    uint8_t f[64] = {};
    put_eth(f, nullptr);
    auto* a = reinterpret_cast<md::ack*>(f + kEth);
    a->h.magic = md::kMagic; a->h.version = md::kVersion;
    a->h.stream = md::kStream; a->h.op = (uint8_t)md::op::ack;
    a->h.hdr_bytes = sizeof(md::ack); a->h.session = g_rx.session;
    a->cum_seq = first_missing();
    a->sack_base = a->cum_seq;
    a->words = 2;
    for (uint32_t i = 0; i < 64; ++i) {
        const uint32_t s = a->sack_base + i;
        if (s < g_rx.got.size() && g_rx.got[s])
            a->sack[i/32] |= 1u << (i%32);
    }
    enqueue(f, kEth + sizeof(md::ack));
}

static void reply_done() {
    uint8_t f[64] = {};
    put_eth(f, nullptr);
    auto* d = reinterpret_cast<md::done*>(f + kEth);
    d->h.magic=md::kMagic; d->h.version=md::kVersion; d->h.stream=md::kStream;
    d->h.op=(uint8_t)md::op::done; d->h.hdr_bytes=sizeof(md::done);
    d->h.session=g_rx.session;
    d->last_seq=g_rx.last_seq;
    d->status = (first_missing() > g_rx.last_seq) ? (uint32_t)md::status::ok
                                                  : (uint32_t)md::status::missing_frames;
    enqueue(f, kEth + sizeof(md::done));
}

static void rx_frame(const uint8_t* f, uint32_t len) {
    if (len < kEth + sizeof(md::hdr)) return;
    const auto* h = reinterpret_cast<const md::hdr*>(f + kEth);
    if (h->magic != md::kMagic || h->stream != md::kStream) return;
    if (g_rx.session == 0) g_rx.session = h->session;
    if (h->session != g_rx.session) return;

    switch ((md::op)h->op) {
    case md::op::probe:
        if (len >= kEth + sizeof(md::probe))
            reply_probe_ack(*reinterpret_cast<const md::probe*>(f + kEth));
        break;
    case md::op::meta: {
        const auto* m = reinterpret_cast<const md::meta*>(f + kEth);
        const uint8_t* pl = f + kEth + sizeof(md::meta);
        if (m->kind == (uint32_t)md::meta_kind::note)
            memcpy(&g_rx.note, pl, sizeof(md::note));
        if (m->kind == (uint32_t)md::meta_kind::memsegs) {
            const uint32_t k = m->bytes / sizeof(md::memseg);
            const auto* s = reinterpret_cast<const md::memseg*>(pl);
            for (uint32_t i = 0; i < k; ++i) g_rx.segs.push_back(s[i]);
        }
        if (m->kind == (uint32_t)md::meta_kind::ksegs)
            memcpy(g_rx.ksegs.data(), pl, sizeof(md::kseg)*4);
        reply_meta_ack(*m);
        break;
    }
    case md::op::data: {
        const auto* d = reinterpret_cast<const md::data*>(f + kEth);
        const uint8_t* pl = f + kEth + sizeof(md::data);
        if (!seg_contains(d->pa, d->bytes)) {
            printf("BAD pa=0x%lx len=%u (not in memsegs)\n",
                   (unsigned long)d->pa, d->bytes);
            break;
        }
        if (g_rx.drop_first_data && !g_rx.dropped && d->seq == 0) {
            g_rx.dropped = true;   // 模拟丢帧
            break;
        }
        memcpy(g_rx.out.data() + d->pa, pl, d->bytes);
        if (g_rx.got.size() < d->seq + 1) g_rx.got.resize(d->seq + 1, 0);
        g_rx.got[d->seq] = 1;
        g_rx.last_seq = d->seq;
        g_rx.bytes += d->bytes;
        g_rx.frames++;
        break;
    }
    case md::op::checkpoint:
        reply_ack();
        break;
    case md::op::end:
        reply_done();
        break;
    default:
        break;
    }
}

static int tx_post(void*, const void* frame, uint32_t len, uint32_t) {
    rx_frame((const uint8_t*)frame, len);
    return 0;
}
static int tx_wait(void*, uint32_t, uint32_t) {
    g_now += 72000;   // 一帧的线上时间
    return 0;
}
static int rx_poll(void*, uint8_t* buf, uint32_t cap, uint32_t timeout, uint32_t* n) {
    g_now += timeout ? 1000 : 0;   // 至少推进 1us，避免假时钟停住
    if (g_rx.ctlq.empty()) return -1;
    auto f = g_rx.ctlq.front(); g_rx.ctlq.pop_front();
    uint32_t k = (uint32_t)f.size(); if (k > cap) k = cap;
    memcpy(buf, f.data(), k); *n = k;
    return 0;
}
static uint64_t now_us(void*) { return g_now; }
static void log_fn(void*, const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vprintf(fmt, ap); va_end(ap); printf("\n");
}

int main(int argc, char** argv) {
    const bool drop = (argc > 1 && argv[1][0] == 'd');

    g_rx.mem.assign(kWinBytes, 0);
    for (uint64_t i = 0; i < kWinBytes; ++i) g_rx.mem[i] = (uint8_t)(i * 131 + 7);
    g_rx.out.assign(kWinBytes, 0xEE);
    g_rx.ksegs.resize(4);
    g_rx.drop_first_data = drop;

    std::vector<phymem_segment> segs = {
        {kSegABase, kSegASize, OS_KERNEL_DATA},
        {0x80000,    0x8000,   EFI_MEMORY_MAPPED_IO},   // 必须跳过
        {kSegBBase,  kSegBSize, freeSystemRam},
    };

    SparrowOS_note_struct_t note{};
    note.logical_processor_count = 4;
    note.GS_complex_base = 0x12345000;

    spdb_md_request req{};
    req.segs = segs.data();
    req.segs_count = segs.size();
    req.note = &note;
    req.window_vbase = (vaddr_t)g_rx.mem.data();
    req.window_bytes = kWinBytes;
    req.dst_mac[0]=2; req.dst_mac[5]=2;
    req.src_mac[0]=2; req.src_mac[5]=1;
    req.session = 0;
    req.burst = 16;
    req.limit_bytes = 0;
    req.stop = nullptr;

    spdb_md_progress prog{};
    spdb_md_platform pf{};
    pf.tx_post=tx_post; pf.tx_wait=tx_wait; pf.rx_poll=rx_poll;
    pf.now_us=now_us; pf.log=log_fn;

    const int rc = spdb_memdump_run(&pf, &req, &prog);
    printf("rc=%d phase=%lu seq=%lu acked=%lu frames=%lu bytes=%lu retrans=%lu\n",
           rc, (unsigned long)prog.phase, (unsigned long)prog.seq,
           (unsigned long)prog.acked, (unsigned long)prog.frames,
           (unsigned long)prog.bytes, (unsigned long)prog.retrans);

    if (rc != 0) return 1;

    // 逐字节比对可 dump 段
    for (const auto& s : segs) {
        if (!mem_type_is_dumpable_ram(s.type)) continue;
        if (memcmp(g_rx.out.data() + s.start, g_rx.mem.data() + s.start, s.size) != 0) {
            printf("MISMATCH seg pa=0x%lx size=0x%lx\n",
                   (unsigned long)s.start, (unsigned long)s.size);
            return 1;
        }
    }
    // MMIO 段必须没被写
    for (uint64_t i = 0x80000; i < 0x88000; ++i)
        if (g_rx.out[i] != 0xEE) { printf("MMIO seg written!\n"); return 1; }

    const uint64_t expect = kSegASize + kSegBSize;
    if (prog.bytes != expect) { printf("bytes %lu != %lu\n",
        (unsigned long)prog.bytes, (unsigned long)expect); return 1; }
    if (g_rx.note.all_dump_bytes_count != expect) {
        printf("note bytes %lu != %lu\n",
            (unsigned long)g_rx.note.all_dump_bytes_count, (unsigned long)expect); return 1;
    }
    if (g_rx.segs.size() != 2) { printf("memsegs=%zu\n", g_rx.segs.size()); return 1; }
    if (drop && prog.retrans == 0) { printf("expected retrans>0\n"); return 1; }

    printf("OK (%s)\n", drop ? "with one dropped frame" : "clean");
    return 0;
}
