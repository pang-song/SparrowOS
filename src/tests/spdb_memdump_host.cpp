/**
 * spdb_memdump_host.cpp — SpDB 流 04 引擎的宿主闭环测试
 *
 * 被测：`../utils/spdb_memdump.cpp`（与 kernel.elf 同一份源）。
 * 假接收端实现线格式（probe/meta/data/checkpoint/end），把 payload 按 PA
 * 落到镜像里，并在 ACK 里报告 cum + 64 位 SACK。四个用例：
 *   ./spdb_memdump_host       干净链路：镜像逐字节比对 + note 字节数对账
 *   ./spdb_memdump_host d     丢 seq=0 一次：验证重传路径与幂等写
 *   ./spdb_memdump_host s     丢 seq=16 八次：验证缺口优先（不再发新数据）
 *   ./spdb_memdump_host l     limit 在段中间截断 + 丢最后一个短帧
 *   ./spdb_memdump_host x     某个 seq 永远收不到：必须在 32 轮后判死退出
 *   ./spdb_memdump_host n     协商降级：提议 4000，接收端只能 1500
 *   ./spdb_memdump_host r     接收端拒绝尺寸（l2_payload=0）→ no_space
 *
 * 四个不变量（任何模式都必须成立）：
 *   · retrans 恰好等于注入的丢包次数（多一次都说明在洪泛）；
 *   · 接收端 max_lag = max_seq_seen - first_missing 不得越过 2×burst；
 *   · 镜像逐字节一致，且没被写到的区域保持 0xEE。
 *   · **所有线上帧长 ≤ 协商值 + 14**（帧尺寸只能来自协商，不能来自常量）。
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
static constexpr uint64_t kWinBytes = 4ull * 1024 * 1024;
// 段 A 故意开到 2 MB：流要够长，重传窗口才有机会「扩散」——
// 38 帧的短流跑不出 M2c 的形状（旧实现 3 轮收尾就报缺帧了）。
static constexpr uint64_t kSegABase = 0x1000;
static constexpr uint64_t kSegASize = 0x200000;
static constexpr uint64_t kMmioBase = 0x280000;
static constexpr uint64_t kMmioSize = 0x8000;
static constexpr uint64_t kSegBBase = 0x300000;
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
    std::vector<uint32_t> drop_budget;  // 按 seq 记「还要吞掉几次」
    uint32_t max_seq_seen = 0;
    uint32_t max_lag = 0;               // max_seq_seen - first_missing() 的峰值
    md::note note{};
    std::vector<md::memseg> segs;
    std::vector<md::kseg> ksegs;
};

static fake_rx g_rx;
static uint64_t g_now = 1000;

// ── 协商桩：接收端的"能力"和发送端的"提议"分开配 ──────────────────
static uint32_t g_rx_l2_cap = 4000;      ///< 接收端能收的 L2 载荷
static uint32_t g_rx_burst_cap = 16;     ///< 接收端建议的 burst 上限
static uint32_t g_max_frame_seen = 0;    ///< 线上最长帧（含 14 B 以太头）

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
    // 真实接收端的规则：能收多大就说多大，绝不回比请求更大的值；
    // 0 = 明确拒绝。
    a->l2_payload = (p.l2_payload < g_rx_l2_cap)
                        ? p.l2_payload
                        : (uint16_t)g_rx_l2_cap;
    a->burst = (p.burst < g_rx_burst_cap) ? p.burst : (uint16_t)g_rx_burst_cap;
    // 与真实接收端一致：拒绝时 status 也要给 no_space（发送端按 status 判）。
    a->status = (a->l2_payload == 0) ? (uint32_t)md::status::no_space
                                     : (uint32_t)md::status::ok;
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
    // 注意：不能只扫到 last_seq —— last_seq 是「见过的最大 seq」，
    // 尾部帧缺失时 last_seq 恰好就是最后一个到达的，会漏判。
    for (uint32_t i = 0; i <= g_rx.max_seq_seen; ++i)
        if (i >= g_rx.got.size() || g_rx.got[i] == 0) return i;
    return g_rx.max_seq_seen + 1;
}

static void note_lag() {
    const uint32_t cum = first_missing();
    const uint32_t lag = (g_rx.max_seq_seen >= cum) ? g_rx.max_seq_seen - cum : 0;
    if (lag > g_rx.max_lag) g_rx.max_lag = lag;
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
    note_lag();
    a->words = 2;
    for (uint32_t i = 0; i < 64; ++i) {
        const uint32_t s = a->sack_base + i;
        if (s < g_rx.got.size() && g_rx.got[s])
            a->sack[i/32] |= 1u << (i%32);
    }
    enqueue(f, kEth + sizeof(md::ack));
}

static void reply_done(uint32_t declared_last) {
    uint8_t f[64] = {};
    put_eth(f, nullptr);
    auto* d = reinterpret_cast<md::done*>(f + kEth);
    d->h.magic=md::kMagic; d->h.version=md::kVersion; d->h.stream=md::kStream;
    d->h.op=(uint8_t)md::op::done; d->h.hdr_bytes=sizeof(md::done);
    d->h.session=g_rx.session;
    d->last_seq=declared_last;
    d->status = (first_missing() > declared_last) ? (uint32_t)md::status::ok
                                                  : (uint32_t)md::status::missing_frames;
    enqueue(f, kEth + sizeof(md::done));
}

static void rx_frame(const uint8_t* f, uint32_t len) {
    if (len < kEth + sizeof(md::hdr)) return;
    if (len > g_max_frame_seen) g_max_frame_seen = len;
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
        if (d->seq < g_rx.drop_budget.size() && g_rx.drop_budget[d->seq] != 0) {
            --g_rx.drop_budget[d->seq];   // 模拟丢帧（可指定同一 seq 连丢几次）
            break;
        }
        memcpy(g_rx.out.data() + d->pa, pl, d->bytes);
        if (g_rx.got.size() < d->seq + 1) g_rx.got.resize(d->seq + 1, 0);
        g_rx.got[d->seq] = 1;
        // last_seq 必须单调：重传会让 d->seq 回退，老的赋值方式会把
        // first_missing() 一起拽回去（实机接收端也栽在同一行）。
        if (d->seq > g_rx.max_seq_seen) g_rx.max_seq_seen = d->seq;
        g_rx.last_seq = g_rx.max_seq_seen;
        note_lag();
        g_rx.bytes += d->bytes;
        g_rx.frames++;
        break;
    }
    case md::op::checkpoint:
        reply_ack();
        break;
    case md::op::end: {
        const auto* e = reinterpret_cast<const md::end_frame*>(f + kEth);
        reply_done((len >= kEth + sizeof(md::end_frame)) ? e->last_seq
                                                         : g_rx.last_seq);
        break;
    }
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
    const char* mode = (argc > 1) ? argv[1] : "";
    const bool drop  = (mode[0] == 'd');   // 丢 seq=0 一次
    const bool storm = (mode[0] == 's');   // 丢 seq=16 八次：重传窗口扩散的形状
    const bool limit = (mode[0] == 'l');   // limit 在段中间截断 + 丢最后那个短帧
    const bool stuck = (mode[0] == 'x');   // 某个 seq 永远收不到：必须判死，不能无限重试
    const bool down  = (mode[0] == 'n');   // 协商降级：提议 4000，接收端只能 1500
    const bool refuse= (mode[0] == 'r');   // 接收端拒绝尺寸 → no_space

    // 帧尺寸：发送端提议 + 接收端能力，最终取较小者。这里不再出现 8960/9000。
    const uint32_t kPropose = 4000;
    if (down) g_rx_l2_cap = 1500;
    if (refuse) g_rx_l2_cap = 0;
    const uint32_t kAccept = (kPropose < g_rx_l2_cap) ? kPropose : g_rx_l2_cap;
    const uint32_t kDataBytes = md::data_payload_for(kAccept);
    // 拒绝模式（cap=0）压根到不了数据阶段，给个 1 只为避免算帧数时除零。
    const uint32_t kNframesDiv = (kDataBytes != 0) ? kDataBytes : 1u;

    // 流长度（帧数）：limit 模式下最后一段被截断，帧数要重算。
    const uint64_t kLimitBytes = 200000;
    const uint32_t kNframes =
        limit ? (uint32_t)((kLimitBytes + kNframesDiv - 1) / kNframesDiv)
              : (uint32_t)((kSegASize + kSegBSize + kNframesDiv - 1) / kNframesDiv);

    g_rx.mem.assign(kWinBytes, 0);
    for (uint64_t i = 0; i < kWinBytes; ++i) g_rx.mem[i] = (uint8_t)(i * 131 + 7);
    g_rx.out.assign(kWinBytes, 0xEE);
    g_rx.ksegs.resize(4);

    g_rx.drop_budget.assign(kNframes, 0);
    uint32_t expect_retrans = 0;
    if (drop) { g_rx.drop_budget[0] = 1; expect_retrans = 1; }
    if (storm) { g_rx.drop_budget[16] = 8; expect_retrans = 8; }
    if (limit) { g_rx.drop_budget[kNframes - 1] = 1; expect_retrans = 1; }
    if (stuck) { g_rx.drop_budget[16] = 0xFFFFFFFFu; }

    std::vector<phymem_segment> segs = {
        {kSegABase, kSegASize, OS_KERNEL_DATA},
        {kMmioBase,  kMmioSize, EFI_MEMORY_MAPPED_IO},  // 必须跳过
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
    req.limit_bytes = limit ? kLimitBytes : 0;
    req.l2_propose = kPropose;
    req.stop = nullptr;

    spdb_md_progress prog{};
    spdb_md_platform pf{};
    pf.tx_post=tx_post; pf.tx_wait=tx_wait; pf.rx_poll=rx_poll;
    pf.now_us=now_us; pf.log=log_fn;

    const int rc = spdb_memdump_run(&pf, &req, &prog);
    printf("rc=%d phase=%lu seq=%lu acked=%lu frames=%lu bytes=%lu retrans=%lu "
           "max_lag=%u l2=%lu data=%lu max_frame=%u\n",
           rc, (unsigned long)prog.phase, (unsigned long)prog.seq,
           (unsigned long)prog.acked, (unsigned long)prog.frames,
           (unsigned long)prog.bytes, (unsigned long)prog.retrans,
           g_rx.max_lag, (unsigned long)prog.l2_payload,
           (unsigned long)prog.data_payload, g_max_frame_seen);

    if (refuse) {
        // 接收端回 l2_payload=0：必须是 no_space，不能"自己挑个尺寸继续发"。
        if (rc != static_cast<int>(md::status::no_space)) {
            printf("refuse: rc=%d，期望 no_space(%d)\n", rc,
                   static_cast<int>(md::status::no_space));
            return 1;
        }
        printf("OK (r: refuse -> no_space)\n");
        return 0;
    }

    if (stuck) {
        // 缺口优先 + 32 轮无进展判死：必须是 ack_timeout，不是活锁。
        if (rc != static_cast<int>(md::status::ack_timeout)) {
            printf("stuck: rc=%d，期望 ack_timeout(%d)\n", rc,
                   static_cast<int>(md::status::ack_timeout));
            return 1;
        }
        printf("OK (x: stalled -> ack_timeout after retries)\n");
        return 0;
    }

    if (rc != 0) return 1;

    // 协商结果必须是两端能力的交集，且线上帧长不得超过它。
    if (prog.l2_payload != kAccept || prog.data_payload != kDataBytes) {
        printf("negotiation: l2=%lu data=%lu，期望 %u/%u\n",
               (unsigned long)prog.l2_payload,
               (unsigned long)prog.data_payload, kAccept, kDataBytes);
        return 1;
    }
    if (g_max_frame_seen > kAccept + kEth) {
        printf("frame too long: %u > %u (l2=%u)\n", g_max_frame_seen,
               kAccept + kEth, kAccept);
        return 1;
    }

    // 逐字节比对「本该被转储的那部分」
    const uint64_t expect = limit ? kLimitBytes : (kSegASize + kSegBSize);
    uint64_t covered = 0;
    for (const auto& s : segs) {
        if (!mem_type_is_dumpable_ram(s.type)) continue;
        uint64_t n = s.size;
        if (limit && covered + n > kLimitBytes) n = kLimitBytes - covered;
        if (memcmp(g_rx.out.data() + s.start, g_rx.mem.data() + s.start, n) != 0) {
            printf("MISMATCH seg pa=0x%lx size=0x%lx\n",
                   (unsigned long)s.start, (unsigned long)n);
            return 1;
        }
        // 段内超出预算的部分必须没被写过
        for (uint64_t i = s.start + n; i < s.start + s.size; ++i)
            if (g_rx.out[i] != 0xEE) { printf("overrun seg pa=0x%lx\n",
                                              (unsigned long)s.start); return 1; }
        covered += n;
    }
    // MMIO 段必须没被写
    for (uint64_t i = kMmioBase; i < kMmioBase + kMmioSize; ++i)
        if (g_rx.out[i] != 0xEE) { printf("MMIO seg written!\n"); return 1; }

    if (prog.bytes != expect) { printf("bytes %lu != %lu\n",
        (unsigned long)prog.bytes, (unsigned long)expect); return 1; }
    if (g_rx.note.all_dump_bytes_count != expect) {
        printf("note bytes %lu != %lu\n",
            (unsigned long)g_rx.note.all_dump_bytes_count, (unsigned long)expect); return 1;
    }
    if (g_rx.segs.size() != 2) { printf("memsegs=%zu\n", g_rx.segs.size()); return 1; }

    // 重传次数必须等于注入的丢包次数（多一次都说明在洪泛）。
    if (prog.retrans != expect_retrans) {
        printf("retrans=%lu != %u\n", (unsigned long)prog.retrans,
               expect_retrans);
        return 1;
    }

    // 核心不变量：接收端看到的「最大 seq - 第一个缺口」不得越过一个 burst。
    // 旧实现每轮都发新 burst，这个 lag 会随轮数单调增长（M2c 的窗口扩散）。
    if (g_rx.max_lag > req.burst * 2) {
        printf("window spread: max_lag=%u > %u\n", g_rx.max_lag,
               req.burst * 2);
        return 1;
    }

    printf("OK (%s)\n", mode[0] ? mode : "clean");
    return 0;
}
