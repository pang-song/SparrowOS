// ── 三世界共用（init.elf / kernel.elf / panic.elf）──────────────────
// 本文件不许 include 任何平台头：时间/日志/TX/RX 全部经 spdb_md_platform。
/**
 * spdb_memdump.cpp — SpDB 流 04 发送引擎（单线程）
 *
 * 协议与判据见 `Docs/ravenfs/spdb_memdump_draft.md`；线上布局见
 * `abi/spdb_memdump.h`。本文件只实现状态机与组帧，不碰寄存器/中断。
 *
 * 三个"必须流水"的地方（数字见草案 §5.1）：
 *   ① 数据：一个 burst 的帧先全部 tx_post，再按序 tx_wait；
 *   ② checkpoint/ack：每 burst 一次，摊到 1.16 ms 的线时上只剩 4–8% 空转；
 *   ③ 重传不缓存 payload：按 seq 走一遍区间表重新定位 PA，重读重发。
 *
 * 单线程纪律：数据/控制帧缓冲是文件内 BSS；没有锁、没有分配、没有线程。
 */

#include "util/spdb_memdump.h"

namespace md = spdb::md;

namespace {

constexpr uint32_t kEthBytes   = md::kEthHeaderBytes;      // 14
/// 帧缓冲的编译期上界：只按协议上限开 BSS，**不代表本次帧长**。
/// 本轮实际帧长全部由 `run_ctx::l2_payload`（协商值）派生。
constexpr uint32_t kFrameBytes =
    kEthBytes + sizeof(md::data) + md::data_payload_for(md::kMaxL2Payload);

constexpr uint32_t kProbeIntervalUs = 200u * 1000u;
constexpr uint64_t kProbeBudgetUs   = 5ull * 1000ull * 1000ull;
constexpr uint32_t kAckTimeoutUs    = 50u * 1000u;
constexpr uint32_t kAckRetries      = 3;

/// 缺口优先模式下，同一个洞连续多少轮 cum 不动就判死（约 32 × RTT）。
constexpr uint32_t kDeficitStallLimit = 32;

/// 进度日志的窗口长度：**每 1 s 落一行本窗口的增量**。
///
/// 为什么不是「每 8 个 burst」：burst=16 时一个窗口线上只占 ~26 ms
/// （16 × 9 KB @ 60 MB/s），140 s 的转储会写 5000+ 行。日志走
/// klog → kshell 环 → rfs 落盘，pwrite 就发生在**被测量的那个线程**里，
/// 等于自己踩测速仪器一脚，还会把 kshell 日志淹掉。
/// 1 s 的窗口在 60 MB/s 上有 ~6700 帧，重传率的分辨率优于 0.5%，
/// 足够回答「丢包率是不是随时间上升」以及「卡死发生在第几秒」。
constexpr uint64_t kProgressLogIntervalUs = 1ull * 1000ull * 1000ull;

/// meta 帧里能装多少条 memseg：**按协商出的载荷算**，不写死。
inline uint32_t segs_per_frame(uint32_t data_bytes)
{
    const uint32_t n = data_bytes / static_cast<uint32_t>(sizeof(md::memseg));
    return (n != 0) ? n : 1u;
}

/// N 个数据窗口 + 1 个控制帧。控制帧要装下 meta 的区间表，所以也按协议上限开。
alignas(64) uint8_t g_data[spdb_md_window][kFrameBytes];
alignas(64) uint8_t g_ctrl[kFrameBytes];

inline uint64_t load_u64(const volatile uint64_t* p)
{
    return __atomic_load_n(p, __ATOMIC_RELAXED);
}

inline void store_u64(volatile uint64_t* p, uint64_t v)
{
    __atomic_store_n(p, v, __ATOMIC_RELAXED);
}

inline bool stop_requested(const spdb_md_request* req)
{
    return req->stop != nullptr && load_u64(req->stop) != 0;
}

inline void put_eth(uint8_t* f, const uint8_t dst[6], const uint8_t src[6])
{
    for (uint32_t i = 0; i < 6; ++i) f[i] = dst[i];
    for (uint32_t i = 0; i < 6; ++i) f[6u + i] = src[i];
    f[12] = 0x88;
    f[13] = 0xB5;
}

inline void init_hdr(md::hdr& h, md::op op, uint16_t hdr_bytes, uint32_t session)
{
    h.magic = md::kMagic;
    h.version = md::kVersion;
    h.stream = md::kStream;
    h.op = static_cast<uint8_t>(op);
    h.flags = 0;
    h.hdr_bytes = hdr_bytes;
    h.session = session;
}

inline uint32_t pad_ctrl_to_min(uint32_t len)
{
    for (uint32_t i = len; i < 60; ++i) g_ctrl[i] = 0;
    return (len < 60) ? 60u : len;
}

/// 可 dump 的段（与 fullmemdump 同一判据，不新增标准）。
inline bool seg_keep(const phymem_segment& s)
{
    return mem_type_is_dumpable_ram(s.type) && s.size != 0;
}

/// 再叠一层本世界的物理访问窗检查：窗外不读（MMIO 洞会让转储变 #PF）。
inline bool seg_usable(const spdb_md_request* req, const phymem_segment& s)
{
    if (!seg_keep(s))
        return false;
    if (req->window_bytes == 0)
        return true;
    return s.start < req->window_bytes &&
           s.size <= req->window_bytes - s.start;
}

/// 数据流游标（按 pure view 顺序把可 dump 段串成一条逻辑流）。
struct stream_cursor {
    uint64_t seg = 0;
    uint64_t off = 0;
    uint64_t bytes = 0;   ///< 唯一载荷字节数（不含重传）
};

struct chunk {
    uint64_t pa = 0;
    uint32_t len = 0;
};

bool next_chunk(const spdb_md_request* req, stream_cursor& cur, chunk& out,
                uint32_t data_bytes)
{
    for (;;) {
        if (cur.seg >= req->segs_count)
            return false;
        const phymem_segment& s = req->segs[cur.seg];
        if (!seg_usable(req, s)) {
            ++cur.seg;
            cur.off = 0;
            continue;
        }
        if (cur.off >= s.size) {
            ++cur.seg;
            cur.off = 0;
            continue;
        }

        const uint64_t remain = s.size - cur.off;
        uint64_t len = (remain > data_bytes) ? data_bytes : remain;
        if (req->limit_bytes != 0) {
            if (cur.bytes >= req->limit_bytes)
                return false;
            const uint64_t left = req->limit_bytes - cur.bytes;
            if (len > left) len = left;
        }

        out.pa = s.start + cur.off;
        out.len = static_cast<uint32_t>(len);
        cur.off += len;
        cur.bytes += len;
        return true;
    }
}

/// 按逻辑序号重新定位（重传用）。
///
/// 不能沿 `next_chunk` 重走：那条路是 O(seq)，重传一来就退化成 O(seq²)。
/// 这里直接查「段的帧数账本」——每段出
/// `ceil(min(size, 剩余 limit) / data_bytes)` 帧——找到所在段后算段内偏移。
/// 复杂度 O(段数)，与 seq 大小无关。
///
/// 语义必须与 `next_chunk` 逐字节一致（含 `limit_bytes` 在段中间截断）。
bool locate_seq(const spdb_md_request* req, uint64_t seq, chunk& out,
                uint32_t data_bytes)
{
    uint64_t base = 0;   // 本段之前的帧号
    uint64_t budget = (req->limit_bytes != 0) ? req->limit_bytes : ~0ull;

    for (uint64_t i = 0; i < req->segs_count; ++i) {
        const phymem_segment& s = req->segs[i];
        if (!seg_usable(req, s))
            continue;

        // limit 把这一段截短时，段内可用字节就是剩下的预算。
        const uint64_t seg_len = (s.size < budget) ? s.size : budget;
        const uint64_t nframes = (seg_len + data_bytes - 1) / data_bytes;

        if (seq < base + nframes) {
            const uint64_t off = (seq - base) * data_bytes;
            uint64_t len = seg_len - off;
            if (len > data_bytes)
                len = data_bytes;
            out.pa = s.start + off;
            out.len = static_cast<uint32_t>(len);
            return true;
        }

        base += nframes;
        budget -= seg_len;
        if (budget == 0)
            return false;   // 预算耗尽：next_chunk 也停在这里
    }
    return false;
}

struct run_ctx {
    const spdb_md_platform* plat;
    const spdb_md_request*  req;
    spdb_md_progress*       prog;
    uint32_t                session;
    uint32_t                burst;
    uint32_t                l2_payload;     ///< 协商后的帧 L2 载荷
    uint32_t                data_bytes;     ///< 每帧数据载荷（见 spdb_md_data_payload）
    uint32_t                segs_per_frame; ///< meta 分片容量（由 data_bytes 派生）
    uint64_t                t0_us;
    uint64_t                cp_rounds;   ///< 已发出的 checkpoint 轮数（含补洞轮）
};

inline void log_line(run_ctx& c, const char* text)
{
    if (c.plat != nullptr && c.plat->log != nullptr)
        c.plat->log(c.plat->ctx, "%s", text);
}

void progress_store(run_ctx& c, spdb_md_phase phase, uint64_t seq,
                    uint64_t acked, uint64_t frames, uint64_t bytes,
                    uint64_t retrans)
{
    if (c.prog == nullptr)
        return;
    store_u64(&c.prog->phase, static_cast<uint64_t>(phase));
    store_u64(&c.prog->seq, seq);
    store_u64(&c.prog->acked, acked);
    store_u64(&c.prog->frames, frames);
    store_u64(&c.prog->bytes, bytes);
    store_u64(&c.prog->retrans, retrans);
    store_u64(&c.prog->last_update_us, c.plat->now_us(c.plat->ctx));
}

int fail(run_ctx& c, md::status st, uint64_t seq, uint64_t acked,
         uint64_t frames, uint64_t bytes, uint64_t retrans)
{
    progress_store(c, spdb_md_phase::failed, seq, acked, frames, bytes, retrans);
    if (c.prog != nullptr)
        store_u64(&c.prog->last_err, static_cast<uint64_t>(st));
    return static_cast<int>(st);
}

/// 发一个控制帧（probe/checkpoint/end/meta），同步等完成。
bool send_ctrl(run_ctx& c, const uint8_t* frame, uint32_t len)
{
    if (c.plat->tx_post(c.plat->ctx, frame, len, spdb_md_ctrl_slot) != 0)
        return false;
    return c.plat->tx_wait(c.plat->ctx, spdb_md_ctrl_slot, 0) == 0;
}

/// 收一个与本次会话匹配的控制帧；timeout 内没有就返回 false。
bool rx_ctl(run_ctx& c, uint32_t timeout_us, uint8_t* out, uint32_t cap,
            uint32_t* out_len)
{
    const uint64_t deadline = c.plat->now_us(c.plat->ctx) + timeout_us;
    for (;;) {
        if (stop_requested(c.req))
            return false;
        const uint64_t now = c.plat->now_us(c.plat->ctx);
        if (now >= deadline)
            return false;
        const uint32_t left = static_cast<uint32_t>(deadline - now);
        if (c.plat->rx_poll(c.plat->ctx, out, cap, left, out_len) != 0)
            return false;

        if (*out_len < kEthBytes + sizeof(md::hdr))
            continue;
        const auto* h = reinterpret_cast<const md::hdr*>(out + kEthBytes);
        if (h->magic != md::kMagic || h->version != md::kVersion ||
            h->stream != md::kStream || h->session != c.session)
            continue;
        return true;
    }
}

/// 等某个 op 的控制帧；期间收到 abort 直接失败。
bool wait_op(run_ctx& c, md::op want, uint32_t timeout_us, void* out_struct,
             uint32_t struct_bytes, md::status* abort_reason)
{
    uint8_t buf[64];
    const uint64_t deadline = c.plat->now_us(c.plat->ctx) + timeout_us;
    for (;;) {
        const uint64_t now = c.plat->now_us(c.plat->ctx);
        if (now >= deadline)
            return false;
        const uint32_t left = static_cast<uint32_t>(deadline - now);
        uint32_t n = 0;
        if (!rx_ctl(c, left, buf, sizeof(buf), &n))
            return false;

        const auto* h = reinterpret_cast<const md::hdr*>(buf + kEthBytes);
        const uint32_t avail = n - kEthBytes;
        if (h->op == static_cast<uint8_t>(md::op::abort) &&
            avail >= sizeof(md::abort_frame)) {
            const auto* a =
                reinterpret_cast<const md::abort_frame*>(buf + kEthBytes);
            if (abort_reason != nullptr)
                *abort_reason = static_cast<md::status>(a->reason);
            return false;
        }
        if (h->op != static_cast<uint8_t>(want))
            continue;
        if (h->hdr_bytes < struct_bytes || avail < struct_bytes)
            continue;
        __builtin_memcpy(out_struct, buf + kEthBytes, struct_bytes);
        return true;
    }
}

// ── 阶段 0：确认接收端 + 协商帧尺寸 ───────────────────────────────
/**
 * 阶段 0 的唯一实质内容：把"我打算发多大的帧"讲清楚，让对方点头或压小。
 *
 * 为什么不能像 v1 那样发送端自己定 9000：两端网卡不同（r8169 侧 9K 巨帧
 * 的坏帧率高，e1000e 侧上限受接口 MTU 限制）。帧长必须落到两端能力的
 * 交集上，而且**交集的上界只有对端知道**。
 *
 * 失败语义（都写进 prog->last_err，宿主/真机都按一个数判）：
 *   · 对端回 0        → no_space（明确拒绝这个尺寸）
 *   · 对端回 > 请求值 → bad_frame（没在协商：v1 接收端硬编码 9000）
 *   · 对端回 < 下限   → no_space（切不出帧）
 */
bool do_probe(run_ctx& c)
{
    const uint32_t nonce = c.session ^ 0xA5A5A5A5u;
    const uint32_t propose = c.req->l2_propose;
    const uint64_t deadline = c.plat->now_us(c.plat->ctx) + kProbeBudgetUs;

    while (c.plat->now_us(c.plat->ctx) < deadline) {
        if (stop_requested(c.req))
            return false;

        uint8_t* f = g_ctrl;
        put_eth(f, c.req->dst_mac, c.req->src_mac);
        auto* p = reinterpret_cast<md::probe*>(f + kEthBytes);
        init_hdr(p->h, md::op::probe, sizeof(md::probe), c.session);
        p->nonce = nonce;
        p->l2_payload = static_cast<uint16_t>(propose);
        p->burst = static_cast<uint16_t>(c.burst);
        if (!send_ctrl(c, f, pad_ctrl_to_min(kEthBytes + sizeof(md::probe))))
            return false;

        md::probe_ack pa{};
        md::status abort_st = md::status::ok;
        if (wait_op(c, md::op::probe_ack, kProbeIntervalUs, &pa, sizeof(pa),
                    &abort_st) &&
            pa.nonce == nonce) {
            const md::status st = static_cast<md::status>(pa.status);
            if (st != md::status::ok) {
                // 对端主动拒绝（当前唯一来源：它接受不了这个尺寸 = no_space）；
                // 原样带出去，别让上机的人看到"no_receiver"去查网线。
                if (c.prog != nullptr)
                    store_u64(&c.prog->last_err, static_cast<uint64_t>(st));
                return false;
            }

            if (pa.l2_payload == 0) {
                if (c.prog != nullptr)
                    store_u64(&c.prog->last_err, static_cast<uint64_t>(md::status::no_space));
                return false;
            }
            if (pa.l2_payload > propose) {
                // 唯一会走到这里的现实场景：对端还是 v1（无条件回 9000）。
                // 与其"接受"一个自己没提议的尺寸，不如直接中止 —— 否则
                // 下一次上机又是一轮莫名的大帧损坏。
                log_line(c, "memdump: probe_ack l2 大于提议 —— 对端没在协商 (v1?)");
                if (c.prog != nullptr)
                    store_u64(&c.prog->last_err, static_cast<uint64_t>(md::status::bad_frame));
                return false;
            }
            if (pa.l2_payload < md::kMinL2Payload || pa.burst == 0 ||
                pa.burst > c.burst) {
                if (c.prog != nullptr)
                    store_u64(&c.prog->last_err, static_cast<uint64_t>(md::status::bad_frame));
                return false;
            }

            c.l2_payload = pa.l2_payload;
            c.data_bytes = md::data_payload_for(c.l2_payload);
            if (c.data_bytes == 0) {
                if (c.prog != nullptr)
                    store_u64(&c.prog->last_err, static_cast<uint64_t>(md::status::no_space));
                return false;
            }
            c.segs_per_frame = segs_per_frame(c.data_bytes);
            c.burst = pa.burst;
            return true;
        }
        if (abort_st != md::status::ok) {
            if (c.prog != nullptr)
                store_u64(&c.prog->last_err, static_cast<uint64_t>(abort_st));
            return false;
        }
    }
    return false;
}

// ── 阶段 1：元数据 ────────────────────────────────────────────────
/**
 * 组 meta 头并发送；**payload 必须已经写在 g_ctrl 的载荷区**
 * （`kEthBytes + sizeof(md::meta)` 之后）。重试时缓冲原样重发。
 */
bool send_meta_built(run_ctx& c, md::meta_kind kind, uint32_t index,
                     uint32_t count, uint32_t bytes)
{
    uint8_t* f = g_ctrl;
    put_eth(f, c.req->dst_mac, c.req->src_mac);
    auto* m = reinterpret_cast<md::meta*>(f + kEthBytes);
    init_hdr(m->h, md::op::meta, sizeof(md::meta), c.session);
    m->kind = static_cast<uint32_t>(kind);
    m->index = index;
    m->count = count;
    m->bytes = bytes;

    const uint32_t len = kEthBytes + sizeof(md::meta) + bytes;
    for (uint32_t attempt = 0; attempt < kAckRetries; ++attempt) {
        if (!send_ctrl(c, f, len))
            return false;
        md::meta_ack ma{};
        md::status abort_st = md::status::ok;
        if (wait_op(c, md::op::meta_ack, kAckTimeoutUs, &ma, sizeof(ma),
                    &abort_st) &&
            ma.kind == static_cast<uint32_t>(kind) && ma.index == index &&
            static_cast<md::status>(ma.status) == md::status::ok)
            return true;
        if (abort_st != md::status::ok)
            return false;
    }
    return false;
}

uint8_t* meta_payload()
{
    return g_ctrl + kEthBytes + sizeof(md::meta);
}

bool do_meta(run_ctx& c)
{
    // ① note（176 B）：静态部分来自调用方。
    md::note n{};
    if (c.req->note != nullptr) {
        const SparrowOS_note_struct_t& src = *c.req->note;
        n.dump_start_posix_s = src.dump_start_posix_s;
        n.start_dump_ns = src.start_dump_ns;
        n.end_dump_ns = src.end_dump_ns;
        n.dump_end_posix_s = src.dump_end_posix_s;
        n.all_dump_bytes_count = src.all_dump_bytes_count;
        n.logical_processor_count = src.logical_processor_count;
        n.executor_x2apic_id = src.executor_x2apic_id;
        n.gs_complex_base = src.GS_complex_base;
        for (uint32_t i = 0; i < 4; ++i) {
            const vm_interval& iv = src.kintervals[i];
            n.kintervals[i].vpn = iv.vpn;
            n.kintervals[i].ppn = iv.ppn;
            n.kintervals[i].npages = iv.npages;
            const pgaccess& a = iv.access;
            uint32_t bits = 0;
            bits |= a.is_kernel ? (1u << 0) : 0u;
            bits |= a.is_writeable ? (1u << 1) : 0u;
            bits |= a.is_readable ? (1u << 2) : 0u;
            bits |= a.is_executable ? (1u << 3) : 0u;
            bits |= a.is_global ? (1u << 4) : 0u;
            bits |= (static_cast<uint32_t>(a.cache_strategy) & 0x7u) << 5;
            n.kintervals[i].access_bits = bits;
        }
    }
    // all_dump_bytes_count：按与数据流相同的筛选/limit 预算一遍。
    {
        uint64_t total = 0;
        for (uint64_t i = 0; i < c.req->segs_count; ++i) {
            const phymem_segment& s = c.req->segs[i];
            if (!seg_usable(c.req, s))
                continue;
            if (c.req->limit_bytes != 0 &&
                total + s.size > c.req->limit_bytes) {
                total = c.req->limit_bytes;
                break;
            }
            total += s.size;
        }
        n.all_dump_bytes_count = total;
    }
    __builtin_memcpy(meta_payload(), &n, sizeof(n));
    if (!send_meta_built(c, md::meta_kind::note, 0, 1, sizeof(n)))
        return false;

    // ② 物理区间表：与 fullmemdump 同一筛选，直接编进 meta 载荷区。
    uint32_t kept_total = 0;
    for (uint64_t i = 0; i < c.req->segs_count; ++i)
        if (seg_usable(c.req, c.req->segs[i])) ++kept_total;
    if (kept_total == 0)
        return false;
    // count = 帧数（不是条目数）：接收端按 index/count 组装分片。
    const uint32_t seg_frames =
        (kept_total + c.segs_per_frame - 1u) / c.segs_per_frame;

    auto* batch = reinterpret_cast<md::memseg*>(meta_payload());
    uint32_t in_batch = 0;
    uint32_t index = 0;
    for (uint64_t i = 0; i < c.req->segs_count; ++i) {
        const phymem_segment& s = c.req->segs[i];
        if (!seg_usable(c.req, s))
            continue;
        batch[in_batch].pa = s.start;
        batch[in_batch].bytes = s.size;
        batch[in_batch].type = static_cast<uint32_t>(s.type);
        batch[in_batch].reserved = 0;
        ++in_batch;
        if (in_batch == c.segs_per_frame) {
            if (!send_meta_built(c, md::meta_kind::memsegs, index, seg_frames,
                                 in_batch * sizeof(md::memseg)))
                return false;
            ++index;
            in_batch = 0;
        }
    }
    if (in_batch != 0) {
        if (!send_meta_built(c, md::meta_kind::memsegs, index, seg_frames,
                             in_batch * sizeof(md::memseg)))
            return false;
    }

    // ③ 内核四段（与 note.kintervals 同源；单独一份便于接收端对账）。
    __builtin_memcpy(meta_payload(), n.kintervals, sizeof(n.kintervals));
    if (!send_meta_built(c, md::meta_kind::ksegs, 0, 1,
                         sizeof(n.kintervals)))
        return false;

    return true;
}

// ── 阶段 2：数据 ──────────────────────────────────────────────────
/// 把一块 chunk 组进 slot 并提交（不等待）。
bool post_data(run_ctx& c, uint64_t seq, const chunk& ch, uint32_t slot)
{
    uint8_t* f = g_data[slot];
    put_eth(f, c.req->dst_mac, c.req->src_mac);
    auto* d = reinterpret_cast<md::data*>(f + kEthBytes);
    init_hdr(d->h, md::op::data, sizeof(md::data), c.session);
    d->pa = ch.pa;
    d->seq = static_cast<uint32_t>(seq);
    d->bytes = static_cast<uint16_t>(ch.len);
    d->flags = 0;

    const auto* src = reinterpret_cast<const uint8_t*>(
        static_cast<uintptr_t>(c.req->window_vbase + ch.pa));
    __builtin_memcpy(f + kEthBytes + sizeof(md::data), src, ch.len);

    return c.plat->tx_post(c.plat->ctx, f,
                           kEthBytes + sizeof(md::data) + ch.len, slot) == 0;
}

bool wait_slot(run_ctx& c, uint32_t slot)
{
    return c.plat->tx_wait(c.plat->ctx, slot, 0) == 0;
}

/// 一批的墙钟分解（微秒）。为什么要有它（2026-11-21）：1.5k 实机轮每批
/// ≈ 19 ms，而 64 帧在 1 Gbps 上只占 0.78 ms。这 18 ms 花在「写描述符」
/// 「等完成」「补洞的 checkpoint 往返」三者中的哪一个，现有的
/// `burst/frames/rate` 三个数分不出来 —— 而这三个方向对应三种完全不同的修法。
struct burst_timing {
    uint64_t post_us;      ///< 64 张描述符写进环 + 一次门铃
    uint64_t wait_us;      ///< 等这一批全部完成
    uint64_t max_wait_us;  ///< 其中最长的**单次** tx_wait（真睡的那一次）
};

/// 一个 burst：先全部 post，再**倒序** wait（从批尾往批首收）。
///
/// 为什么倒着等（设计方 2026-11-21）：`tx_wait` 是阻塞等待，一次真睡就要
/// 付一次「ISR 唤醒任务」的固定代价。正向等的话，批内每一帧都会各睡一次
/// —— 2026-11-20 的 1.5k 实机轮（`memdump_1.5k_merge_r2`）量到 3,300 fps、
/// 4.5 MB/s：帧长 1514 B 的线上时间只有 12 µs。同一台机同一条线上 9 KB 帧
/// 却是 100 MB/s —— 差别只在"一次唤醒能摊到几帧"。
///
/// 倒序之后只有**第一次** wait 会真的睡（等批尾），其余 62 次谓词已置位、
/// 立即返回，一批只剩一次唤醒。
///
/// 正确性不靠硬件顺序，靠回收器：`tx_reap_isr` 只沿 `dirty → cur` 递增推进
/// （`if (desc[idx].opts1 & DescOwn) break;` 就是这条假设）。所以批尾的
/// `cookie->done` 一旦置位，同批更早的那些在**同一次**回收里必然已被置位，
/// 后续 `tx_wait` 不是"赌它完成了"，而是确定性地看到已置位的谓词。
/// 错误检查一个不少：每帧照样走 `tx_wait`，`status != 0` 照样报。
///
/// 2026-11-21 复跑结论（`memdump_1.5k_merge_r4`）：吞吐**没有变化**
/// （中位仍是 3,392 fps）。所以上面那段"唤醒代价"的推断是错的，倒序等
/// 留着只是不再做无用功；真正的 19 ms 要靠 `burst_timing` 分出来。
bool send_burst(run_ctx& c, uint64_t first_seq, const chunk* chunks, uint32_t n,
                burst_timing* tm)
{
    const uint64_t t_post0 = c.plat->now_us(c.plat->ctx);
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t slot =
            static_cast<uint32_t>((first_seq + i) % spdb_md_window);
        if (!post_data(c, first_seq + i, chunks[i], slot))
            return false;
    }
    const uint64_t t_wait0 = c.plat->now_us(c.plat->ctx);

    uint64_t max_wait = 0;
    for (uint32_t k = n; k-- > 0;) {
        const uint32_t slot =
            static_cast<uint32_t>((first_seq + k) % spdb_md_window);
        const uint64_t w0 = c.plat->now_us(c.plat->ctx);
        if (!wait_slot(c, slot))
            return false;
        const uint64_t dt = c.plat->now_us(c.plat->ctx) - w0;
        if (dt > max_wait)
            max_wait = dt;
    }

    if (tm != nullptr) {
        tm->post_us = t_wait0 - t_post0;
        tm->wait_us = c.plat->now_us(c.plat->ctx) - t_wait0;
        tm->max_wait_us = max_wait;
    }
    return true;
}

/// 发 checkpoint 并等 ack（失败重发 checkpoint）。
bool send_checkpoint(run_ctx& c, uint64_t last_seq, uint64_t frames,
                     uint64_t bytes, md::ack* out_ack)
{
    for (uint32_t attempt = 0; attempt < kAckRetries; ++attempt) {
        uint8_t* f = g_ctrl;
        put_eth(f, c.req->dst_mac, c.req->src_mac);
        auto* cp = reinterpret_cast<md::checkpoint*>(f + kEthBytes);
        init_hdr(cp->h, md::op::checkpoint, sizeof(md::checkpoint), c.session);
        cp->last_seq = static_cast<uint32_t>(last_seq);
        cp->frames = static_cast<uint32_t>(frames);
        cp->bytes = static_cast<uint32_t>(bytes);
        if (!send_ctrl(c, f, pad_ctrl_to_min(kEthBytes + sizeof(md::checkpoint))))
            return false;

        md::status abort_st = md::status::ok;
        if (wait_op(c, md::op::ack, kAckTimeoutUs, out_ack, sizeof(*out_ack),
                    &abort_st))
            return true;
        if (abort_st != md::status::ok)
            return false;
    }
    return false;
}

bool ack_says_received(const md::ack& a, uint32_t seq)
{
    if (seq < a.cum_seq)
        return true;
    if (seq < a.sack_base)
        return false;
    const uint32_t bit = seq - a.sack_base;
    if (bit >= 64)
        return false;
    return ((a.sack[bit / 32] >> (bit % 32)) & 1u) != 0;
}

/// 重发 [from, to] 里 ack 判定缺失的帧；重读同一 PA。
///
/// **上界必须夹到 SACK 能表达的范围（sack_base + 63）**：超出这个范围
/// ack 无法表态，旧实现一律当"没收到"整段重发 —— 这就是 M2c 里补发窗口
/// 跟着 last_seq 一起膨胀的放大器。夹住之后，窗口外的帧留给下一轮
/// checkpoint（那时 sack_base 会随 cum 前移）再判断。
bool resend_missing(run_ctx& c, const md::ack& a, uint64_t from, uint64_t to,
                    uint64_t* retrans, uint64_t* frames)
{
    if (from > to)
        return true;

    uint64_t hi = static_cast<uint64_t>(a.sack_base) + 63ull;
    if (hi < from)
        hi = from;      // ack 信息不足时，至少把第一个洞补一次
    if (hi > to)
        hi = to;

    for (uint64_t s = from; s <= hi; ++s) {
        if (ack_says_received(a, static_cast<uint32_t>(s)))
            continue;
        chunk ch{};
        if (!locate_seq(c.req, s, ch, c.data_bytes))
            continue;
        const uint32_t slot = static_cast<uint32_t>(s % spdb_md_window);
        if (!post_data(c, s, ch, slot))
            return false;
        if (!wait_slot(c, slot))
            return false;
        ++(*retrans);
        ++(*frames);
    }
    return true;
}

/// 缺口优先（deficit）：只要 `cum` 还落在 `last_seq` 之内，就**不发新数据**，
/// 只把 SACK 能表达的缺口补平。
///
/// 为什么必须这样：旧循环每轮「补洞」和「发新 burst」并行。第一个洞只要
/// 补不上，`last_seq` 就单调前进，补发窗口跟着膨胀；而 SACK 只有 64 位，
/// 更远的帧一律判"没收到" → 越补越多 → 接收端缓冲溢出 → 越丢越多。
/// M2c 现场 `retrans=21593 / frames=22489`（≈96%）就是这条活锁。
///
/// 判死：连续 `kDeficitStallLimit` 轮 `cum` 原地不动，说明这个洞补不上，
/// 直接带 `ack_timeout` 退出 —— 继续重试只会把链路再淹一次。
///
/// @return 0 = 已补齐（cum > last_seq）；非 0 = `md::status` 的整数值。
int fill_holes(run_ctx& c, uint64_t last_seq, uint64_t* acked, uint64_t* frames,
               uint64_t* bytes, uint64_t* retrans)
{
    uint32_t stalled = 0;
    for (;;) {
        if (stop_requested(c.req))
            return static_cast<int>(md::status::stopped);

        md::ack a{};
        if (!send_checkpoint(c, last_seq, *frames, *bytes, &a))
            return static_cast<int>(md::status::ack_timeout);
        ++c.cp_rounds;

        const uint64_t before = *acked;
        *acked = a.cum_seq;
        if (*acked > last_seq)
            return 0;                       // 没有缺口

        stalled = (*acked > before) ? 0u : stalled + 1u;
        if (stalled >= kDeficitStallLimit)
            return static_cast<int>(md::status::ack_timeout);

        if (!resend_missing(c, a, *acked, last_seq, retrans, frames))
            return static_cast<int>(md::status::tx_error);
    }
}

}  // namespace

int spdb_memdump_run(const spdb_md_platform* plat, const spdb_md_request* req,
                     spdb_md_progress* prog)
{
    if (plat == nullptr || req == nullptr || prog == nullptr ||
        plat->tx_post == nullptr || plat->tx_wait == nullptr ||
        plat->rx_poll == nullptr || plat->now_us == nullptr)
        return static_cast<int>(md::status::bad_state);

    // 提议的帧尺寸必须由调用方给全，且落在协议区间内。
    // 引擎不提供默认值：默认值就是下一处硬编码。
    if (req->l2_propose < md::kMinL2Payload ||
        req->l2_propose > md::kMaxL2Payload)
        return static_cast<int>(md::status::bad_state);
    if (md::data_payload_for(req->l2_propose) == 0)
        return static_cast<int>(md::status::bad_state);

    run_ctx c{};
    c.plat = plat;
    c.req = req;
    c.prog = prog;
    c.session = (req->session != 0)
                    ? req->session
                    : static_cast<uint32_t>(plat->now_us(plat->ctx) ^ 0x5DB5A5A5u);
    c.burst = (req->burst != 0) ? req->burst : spdb_md_window;
    if (c.burst > spdb_md_window)
        c.burst = spdb_md_window;
    c.t0_us = plat->now_us(plat->ctx);
    store_u64(&c.prog->session, c.session);

    // ── 阶段 0 ──
    progress_store(c, spdb_md_phase::probe, 0, 0, 0, 0, 0);
    if (!do_probe(c)) {
        // do_probe 会把**具体原因**写进 last_err（no_space / bad_frame /
        // 对端 abort）。以前这里一律盖成 no_receiver，把"对端拒了尺寸"
        // 和"对端不存在"混成一条 —— 上机时正是最需要区分的两件事。
        md::status st = md::status::no_receiver;
        if (stop_requested(req))
            st = md::status::stopped;
        else if (prog->last_err != 0)
            st = static_cast<md::status>(prog->last_err);
        return fail(c, st, 0, 0, 0, 0, 0);
    }
    log_line(c, "memdump: receiver alive (probe_ack)");
    if (c.prog != nullptr) {
        store_u64(&c.prog->l2_payload, c.l2_payload);
        store_u64(&c.prog->data_payload, c.data_bytes);
    }
    if (c.plat->log != nullptr)
        c.plat->log(c.plat->ctx,
                    "memdump: negotiated l2=%u data=%u (%u segs/meta) burst=%u "
                    "(proposed l2=%u)",
                    (unsigned)c.l2_payload, (unsigned)c.data_bytes,
                    (unsigned)c.segs_per_frame, (unsigned)c.burst,
                    (unsigned)req->l2_propose);

    // ── 阶段 1 ──
    progress_store(c, spdb_md_phase::meta, 0, 0, 0, 0, 0);
    if (!do_meta(c)) {
        const bool stopped = stop_requested(req);
        return fail(c, stopped ? md::status::stopped : md::status::meta_timeout,
                    0, 0, 0, 0, 0);
    }
    log_line(c, "memdump: metadata acked (note + memsegs + ksegs)");

    // ── 阶段 2 ──
    stream_cursor cur{};
    uint64_t seq = 0;
    uint64_t frames = 0;
    uint64_t bytes = 0;
    uint64_t retrans = 0;
    uint64_t acked = 0;
    uint64_t last_seq = ~0ull;

    // 进度日志的窗口基线（见 kProgressLogIntervalUs 的注释）。
    uint64_t bursts = 0;
    uint64_t log_prev_us = c.t0_us;
    uint64_t prev_frames = 0;
    uint64_t prev_retrans = 0;
    uint64_t prev_bytes = 0;
    uint64_t prev_cp = 0;
    uint64_t prev_bursts = 0;
    // 窗口内的墙钟分解（微秒，累加）
    uint64_t w_post_us = 0;
    uint64_t w_wait_us = 0;
    uint64_t w_fill_us = 0;
    uint64_t w_maxwait_us = 0;

    progress_store(c, spdb_md_phase::data, 0, 0, 0, 0, 0);

    for (;;) {
        if (stop_requested(req))
            return fail(c, md::status::stopped, seq, acked, frames, bytes,
                        retrans);

        // 有新数据才装 burst。装不到 = 流已经发完，转入收尾；
        // 但**上一次 burst 的缺口必须先补平**（由下面的 fill_holes 保证）。
        chunk chunks[spdb_md_window];
        const uint64_t first = seq;
        uint32_t n = 0;
        while (n < c.burst) {
            chunk ch{};
            if (!next_chunk(req, cur, ch, c.data_bytes))
                break;
            chunks[n++] = ch;
            ++frames;
            bytes += ch.len;
            ++seq;
        }
        if (n == 0)
            break;

        burst_timing tm{};
        if (!send_burst(c, first, chunks, n, &tm))
            return fail(c, md::status::tx_error, seq, acked, frames, bytes,
                        retrans);
        ++bursts;
        last_seq = seq - 1;
        w_post_us += tm.post_us;
        w_wait_us += tm.wait_us;
        if (tm.max_wait_us > w_maxwait_us)
            w_maxwait_us = tm.max_wait_us;

        // 缺口优先：补齐了才允许发下一个 burst —— 这是「不再洪泛」的关键。
        const uint64_t t_fill0 = c.plat->now_us(c.plat->ctx);
        const int frc = fill_holes(c, last_seq, &acked, &frames, &bytes,
                                   &retrans);
        w_fill_us += c.plat->now_us(c.plat->ctx) - t_fill0;
        if (frc != 0)
            return fail(c, static_cast<md::status>(frc), seq, acked, frames,
                        bytes, retrans);

        progress_store(c, spdb_md_phase::data, seq, acked, frames, bytes,
                       retrans);

        // ── 每秒一行「本窗口」增量 ─────────────────────────────────
        // 累计数看不出「丢包率是否随时间上升」，而这正是 M2c 复跑要回答的：
        //   · retx% 逐窗口爬升 → 有个资源在耗尽（接收端 socket 缓冲 / 描述符 /
        //     ack 处理不过来），修法是流控而不是重发；
        //   · retx% 平稳在某个值 → 每帧独立的固定丢包概率，修法在驱动/线缆。
        // `burst` 与 `cp`（checkpoint 轮数）同时给出：正常时两者都 ≈ 窗口内
        // 的 burst 数；cp 远大于 burst = 每个洞都多花了几轮 ACK，即 ack 侧变慢。
        const uint64_t now_us = c.plat->now_us(c.plat->ctx);
        if (now_us - log_prev_us >= kProgressLogIntervalUs) {
            const uint64_t dt_us = now_us - log_prev_us;
            const uint64_t w_frames = frames - prev_frames;
            const uint64_t w_retx = retrans - prev_retrans;
            const uint64_t w_bytes = bytes - prev_bytes;
            const uint64_t pct = (w_frames != 0) ? (w_retx * 100ull / w_frames) : 0;
            const uint64_t kbs = (dt_us != 0) ? (w_bytes * 1000ull / dt_us) : 0;
            const uint64_t ls = (seq == 0) ? 0 : (seq - 1);
            const uint64_t lag = (acked < ls) ? (ls - acked) : 0;
            if (c.plat->log != nullptr)
                c.plat->log(c.plat->ctx,
                            "memdump: t=%lums win=%lums burst=%lu frames=%lu "
                            "retx=%lu (%lu%%) uniq=%lu rate=%luKB/s seq=%lu "
                            "ack=%lu lag=%lu cp=%lu",
                            (unsigned long)((now_us - c.t0_us) / 1000ull),
                            (unsigned long)(dt_us / 1000ull),
                            (unsigned long)(bursts - prev_bursts),
                            (unsigned long)w_frames,
                            (unsigned long)w_retx,
                            (unsigned long)pct,
                            (unsigned long)(w_frames - w_retx),
                            (unsigned long)kbs,
                            (unsigned long)ls,
                            (unsigned long)acked,
                            (unsigned long)lag,
                            (unsigned long)(c.cp_rounds - prev_cp));

            // 第二条：把这一秒的墙钟拆到三个候选瓶颈上（每批均值）。
            // 判读口径：
            //   · post 大   → 写描述符/页表翻译/门铃本身贵；
            //   · wait 大且 maxwait ≈ wait/burst → 一批只真睡一次，
            //     那问题在"最后那一帧多久才完成"（MAC 供帧或被 ISR 拖）；
            //   · wait 大但 maxwait 小 → 64 次 wait 都在睡，唤醒路径有问题；
            //   · fill 大   → checkpoint/ACK 往返，跟帧长无关的固定开销。
            {
                const uint64_t wb = bursts - prev_bursts;
                const uint64_t d = (wb != 0) ? wb : 1ull;
                if (c.plat->log != nullptr)
                    c.plat->log(c.plat->ctx,
                                "memdump: timing post=%luus wait=%luus "
                                "maxwait=%luus fill=%luus (每批均值)",
                                (unsigned long)(w_post_us / d),
                                (unsigned long)(w_wait_us / d),
                                (unsigned long)w_maxwait_us,
                                (unsigned long)(w_fill_us / d));
            }
            log_prev_us = now_us;
            prev_frames = frames;
            prev_retrans = retrans;
            prev_bytes = bytes;
            prev_cp = c.cp_rounds;
            prev_bursts = bursts;
            w_post_us = 0;
            w_wait_us = 0;
            w_fill_us = 0;
            w_maxwait_us = 0;
        }
    }

    // 走到这里 = 所有帧都发完，且每轮退出时 cum 都已越过当时的 last_seq。
    // 收尾不再重复补洞，只把最后的对账状态写进进度。
    progress_store(c, spdb_md_phase::finish, seq, acked, frames, bytes,
                   retrans);

    // ── 阶段 3：END / DONE ──
    md::done dn{};
    bool done_ok = false;
    for (uint32_t attempt = 0; attempt < kAckRetries && !done_ok; ++attempt) {
        uint8_t* f = g_ctrl;
        put_eth(f, req->dst_mac, req->src_mac);
        auto* e = reinterpret_cast<md::end_frame*>(f + kEthBytes);
        init_hdr(e->h, md::op::end, sizeof(md::end_frame), c.session);
        e->last_seq = static_cast<uint32_t>((last_seq == ~0ull) ? 0 : last_seq);
        e->frames = static_cast<uint32_t>(frames);
        e->bytes = bytes;
        const uint64_t elapsed = c.plat->now_us(c.plat->ctx) - c.t0_us;
        e->elapsed_ms = static_cast<uint32_t>(elapsed / 1000ull);
        e->reserved = 0;
        if (!send_ctrl(c, f, pad_ctrl_to_min(kEthBytes + sizeof(md::end_frame))))
            return fail(c, md::status::tx_error, seq, acked, frames, bytes,
                        retrans);

        md::status abort_st = md::status::ok;
        if (wait_op(c, md::op::done, kAckTimeoutUs, &dn, sizeof(dn), &abort_st)) {
            if (static_cast<md::status>(dn.status) == md::status::ok) {
                done_ok = true;
                break;
            }
            return fail(c, static_cast<md::status>(dn.status), seq, acked,
                        frames, bytes, retrans);
        }
        if (abort_st != md::status::ok)
            return fail(c, abort_st, seq, acked, frames, bytes, retrans);
    }
    if (!done_ok)
        return fail(c, md::status::end_timeout, seq, acked, frames, bytes,
                    retrans);

    progress_store(c, spdb_md_phase::done, seq, acked, frames, bytes, retrans);
    if (c.plat->log != nullptr) {
        const uint64_t denom = (frames != 0) ? frames : 1ull;
        c.plat->log(c.plat->ctx,
                    "memdump: done frames=%lu retrans=%lu (%lu%%) bytes=%lu",
                    (unsigned long)frames, (unsigned long)retrans,
                    (unsigned long)(retrans * 100ull / denom),
                    (unsigned long)bytes);
    }
    return 0;
}
