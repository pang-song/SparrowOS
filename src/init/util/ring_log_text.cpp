/**
 * ring_log_text.cpp — 环 → 可读文本的渲染器（与 dev_tools/logtext/logtext.py 同规则）
 *
 * 走链规则（逐条对齐 logtext.py 的 walk_ring）：
 *   valid = min(mileage, buff_size)；start = mileage - valid；
 *   起点可能落在某条记录的中段（更老的记录被覆盖了一半）→ 先按 8B 步长向前
 *   找第一条 magic 完整的记录，找到后才连续走；
 *   头不允许跨环尾（放不下就整条挪到下一圈圈首），body 允许跨环尾；
 *   下一条的里程 = 当前里程 + 17 + len（不是 + take —— 被 mileage 截断的记录
 *   也算占用它自己声明的长度，与 logtext.py 一致）。
 *
 * 为什么两遍：信息块里的 decoded / seq 区间必须写在文件开头，而它们只有走完
 * 链才知道。环最大 2MiB、走链是纯内存扫描，两遍的成本可以忽略；换来的是
 * 「文件开头就能看出这次抓到多少条」，而不是把统计塞在文件尾。
 *
 * 输出上限：每条记录至少占 17B 环空间，故条数 ≤ valid/17；每行固定开销
 * （两个方括号 + 空格 + level 列 + 换行）约 30B，加上 body 字节数不超过环，
 * 总输出 < valid * 2.8。2MiB 环最多约 5.7MiB 文本，流式写出，不占额外内存。
 */
#include "abi/base_types.h"
#include "init/util/ring_log_text.h"

namespace ringtext {

namespace {

constexpr u32 rec_hdr_bytes = 17;      ///< log_record_head_t（packed）
constexpr u8  rec_magic1    = 0xA5;
constexpr u8  rec_magic2    = 0x5A;
constexpr u32 sync_scan_slots = 256;   ///< 同步阶段最多跳多少个 8B 槽

constexpr const char* level_names[6] = {
    "INVALID", "INFO", "NOTICE", "WARNING", "ERROR", "FATAL"
};

inline u64 align8(u64 v) { return (v + 7) & ~(u64)7; }

/// 环内第 i 个字节（size != 0 由调用方保证）
inline u8 at(const u8* buf, u64 size, u64 off)
{
    return buf[off % size];
}

/// 一次 read_record 的结果
struct hit {
    u64 mile;        ///< 实际读头的里程（头贴环尾时被推到圈首）
    u64 seq;
    u64 ts;
    u8  level;
    bool     truncated;
    const u8* b1;
    u32 n1;
    const u8* b2;
    u32 n2;
    u64 next;        ///< 下一条记录的里程
};

/**
 * 在里程 mile 处尝试读一条记录。语义与 logtext.py 的 read_record 一致。
 * @return true = 读到了完整头；false = 这里没有记录（调用方决定同步/断开）
 */
bool read_record(const u8* buf, u64 size, u64 mile,
                 u64 mileage, hit* out)
{
    if (mile + rec_hdr_bytes > mileage) return false;

    u64 pos = mile % size;
    if (pos + rec_hdr_bytes > size) {          /* 头放不下 → 整条挪到圈首 */
        mile += size - pos;
        if (mile + rec_hdr_bytes > mileage) return false;
        pos = 0;
    }

    u8 hb[rec_hdr_bytes];
    for (u32 i = 0; i < rec_hdr_bytes; ++i) hb[i] = at(buf, size, pos + i);

    const u16 len   = (u16)((u16)hb[0] | ((u16)hb[1] << 8));
    const u8  magic1 = hb[3];
    const u8  magic2 = hb[16];
    const u8  level  = hb[2];

    if (magic1 != rec_magic1 || magic2 != rec_magic2) return false;
    if (level > 5) return false;
    if ((u64)len > size) return false;

    u64 seq = (u64)hb[4] | ((u64)hb[5] << 8) |
                   ((u64)hb[6] << 16) | ((u64)hb[7] << 24);
    u64 ts = 0;
    for (int i = 15; i >= 8; --i) ts = (ts << 8) | (u64)hb[i];

    const u64 avail = mileage - (mile + rec_hdr_bytes);
    const bool truncated = (u64)len > avail;
    const u64 take  = truncated ? avail : (u64)len;
    if (take > 0xFFFFFFFFull) return false;   /* 本移植的环远小于 4G，防御 */

    const u64 boff  = (mile + rec_hdr_bytes) % size;
    const u64 first = (boff + take <= size) ? take : (size - boff);

    out->mile      = mile;
    out->seq       = seq;
    out->ts        = ts;
    out->level     = level;
    out->truncated = truncated;
    out->b1        = buf + boff;
    out->n1        = (u32)first;
    out->b2        = buf;
    out->n2        = (u32)(take - first);
    out->next      = mile + rec_hdr_bytes + (u64)len;
    return true;
}

/// 渲染输出的小缓冲：凑满 2KiB 交一次 emit，减少 pwrite 次数
struct out_buf {
    emit_fn emit;
    void*   ctx;
    char    buf[2048];
    u32 n;
    int     rc;
};

void flush(out_buf& o)
{
    if (o.rc != 0 || o.n == 0) return;
    if (o.emit(o.ctx, o.buf, o.n) != 0) o.rc = -1;
    o.n = 0;
}

void put(out_buf& o, const char* p, u64 n)
{
    for (u64 i = 0; i < n && o.rc == 0; ++i) {
        if (o.n == sizeof(o.buf)) flush(o);
        if (o.rc != 0) return;
        o.buf[o.n++] = p[i];
    }
}

void putc(out_buf& o, char c) { put(o, &c, 1); }

void puts(out_buf& o, const char* s)
{
    u64 n = 0;
    while (s[n] != '\0') ++n;
    put(o, s, n);
}

void put_u64(out_buf& o, u64 v)
{
    char t[24];
    int k = 0;
    if (v == 0) t[k++] = '0';
    while (v != 0) { t[k++] = (char)('0' + (int)(v % 10)); v /= 10; }
    while (k > 0) putc(o, t[--k]);
}

/// level 名字左对齐到 7 列（等价 printf 的 %-7s）
void put_level(out_buf& o, u8 level)
{
    const char* s = (level < 6) ? level_names[level] : "UNKNOWN";
    u32 n = 0;
    while (s[n] != '\0') ++n;
    put(o, s, n);
    for (u32 i = n; i < 7; ++i) putc(o, ' ');
}

void put_body(out_buf& o, const record& r)
{
    for (u32 seg = 0; seg < 2; ++seg) {
        const u8* p = (seg == 0) ? r.b1 : r.b2;
        const u32 n = (seg == 0) ? r.n1 : r.n2;
        for (u32 i = 0; i < n; ++i) {
            const u8 c = p[i];
            if (c == '\r') continue;            /* 与 logtext.py 一样丢掉 CR */
            if (c == 0) { put(o, "\\0", 2); continue; }  /* 脏 NUL 显式可见 */
            putc(o, (char)c);                    /* body 是 UTF-8，原样透传 */
        }
    }
}

/// 渲染用的 visitor：把一条记录格式化成一行
void render_record(void* ctx, const record& r)
{
    out_buf* o = static_cast<out_buf*>(ctx);
    putc(*o, '['); put_u64(*o, r.ts);
    putc(*o, ']'); putc(*o, ' ');
    putc(*o, '['); put_u64(*o, r.seq);
    putc(*o, ']'); putc(*o, ' ');
    putc(*o, '['); put_level(*o, r.level);
    putc(*o, ']'); putc(*o, ' ');
    put_body(*o, r);
    putc(*o, '\n');
}

} // namespace

int walk(const leave_with_log_header* hdr, const void* ring, u64 ring_bytes,
         void (*visit)(void* ctx, const record& r), void* ctx, stats* out)
{
    if (hdr == nullptr || ring == nullptr || out == nullptr) return -1;

    stats st{};
    st.broken_at = ~(u64)0;

    u64 size = ring_bytes;
    if (hdr->buff_size != 0 && hdr->buff_size < size) size = hdr->buff_size;
    if (size == 0) { *out = st; return 0; }

    const u64 mileage = hdr->mileage;
    const u64 valid   = (mileage < size) ? mileage : size;
    const u64 start   = mileage - valid;
    st.valid_bytes   = valid;
    st.start_mileage = start;
    st.wrap          = mileage / size;

    const u8* buf = static_cast<const u8*>(ring);

    /* ── 同步：按 8B 步长找第一个完整记录头 ── */
    u64 mile = align8(start);
    hit h{};
    bool found = false;
    for (u32 i = 0; i < sync_scan_slots; ++i) {
        if (mile + rec_hdr_bytes > mileage) break;
        if (read_record(buf, size, mile, mileage, &h)) { found = true; break; }
        mile += 8;
        ++st.sync_skipped;
    }
    if (!found) { *out = st; return 0; }

    /* ── 连续走链 ── */
    bool have_prev = false;
    u64 prev_seq = 0;
    while (mile < mileage) {
        if (!read_record(buf, size, mile, mileage, &h)) {
            st.broken = true;
            st.broken_at = mile;
            break;
        }
        /* seq 必须严格递增（accumulate_record_count 单调）；回退说明撞上了
         * 上一圈的残留记录，不是本链上的东西，停在这里而不是当新数据输出。 */
        if (have_prev && h.seq <= prev_seq) {
            st.broken = true;
            st.broken_at = mile;
            st.seq_regressed = true;
            break;
        }
        have_prev = true;
        prev_seq = h.seq;

        ++st.decoded;
        if (st.decoded == 1) st.first_seq = h.seq;
        st.last_seq = h.seq;
        if (h.truncated) ++st.truncated;

        if (visit != nullptr) {
            record r;
            r.seq = h.seq;
            r.ts = h.ts;
            r.level = h.level;
            r.truncated = h.truncated;
            r.b1 = h.b1;
            r.n1 = h.n1;
            r.b2 = h.b2;
            r.n2 = h.n2;
            visit(ctx, r);
        }

        if (h.next <= mile) break;      /* 防御：理论上不可能，避免死循环 */
        mile = align8(h.next);
    }

    *out = st;
    return 0;
}

int scan(const leave_with_log_header* hdr, const void* ring, u64 ring_bytes,
         stats* out)
{
    return walk(hdr, ring, ring_bytes, nullptr, nullptr, out);
}

int render(const leave_with_log_header* hdr, const void* ring, u64 ring_bytes,
           emit_fn emit, void* ctx, stats* out)
{
    if (hdr == nullptr || emit == nullptr) return -1;

    stats st{};
    if (walk(hdr, ring, ring_bytes, nullptr, nullptr, &st) != 0) return -1;

    out_buf o{};
    o.emit = emit;
    o.ctx  = ctx;
    o.rc   = 0;

    /* ── 信息块：与 logtext.py 的 `#` 头同构 ── */
    puts(o, "# 文本由 init.elf 的 leave_with_log sink 直接渲染（无二进制原件）；"
            "解析规则见 dev_tools/logtext/README.md\n");
    puts(o, "# leave_with_log: magic=LWL1 version=");
    put_u64(o, hdr->version);
    puts(o, " header_bytes=");
    put_u64(o, hdr->header_bytes);
    puts(o, " payload=");
    put_u64(o, hdr->payload_bytes);
    puts(o, " records=");
    put_u64(o, hdr->record_count);
    puts(o, " mileage=");
    put_u64(o, hdr->mileage);
    puts(o, " uuid=");
    {
        char uuid[BOOT_CFG_UUID_STR_MAX + 1];
        u32 i = 0;
        for (; i < BOOT_CFG_UUID_STR_MAX && hdr->target_uuid[i] != '\0'; ++i)
            uuid[i] = hdr->target_uuid[i];
        uuid[i] = '\0';
        puts(o, uuid);
    }
    putc(o, '\n');

    puts(o, "# ring: buff_size=");
    put_u64(o, hdr->buff_size);
    puts(o, " valid_bytes=");
    put_u64(o, st.valid_bytes);
    puts(o, " start_mileage=");
    put_u64(o, st.start_mileage);
    puts(o, " wrap=");
    put_u64(o, st.wrap);
    putc(o, '\n');

    puts(o, "# decoded=");
    put_u64(o, st.decoded);
    puts(o, " records (seq ");
    put_u64(o, st.first_seq);
    puts(o, "..");
    put_u64(o, st.last_seq);
    puts(o, ") sync_skipped=");
    put_u64(o, st.sync_skipped);
    putc(o, '\n');

    if (st.decoded != hdr->record_count) {
        puts(o, "# ⚠ 头部快照 record_count=");
        put_u64(o, hdr->record_count);
        puts(o, " 与实际解析 ");
        put_u64(o, st.decoded);
        puts(o, " 条不符\n");
    }
    if (st.broken) {
        puts(o, "# ⚠ 走链在 mileage=");
        put_u64(o, st.broken_at);
        puts(o, st.seq_regressed ? " 断开：seq 未递增（回退到上一圈残留）\n"
                                 : " 断开：魔数不匹配\n");
    }
    if (st.truncated != 0) {
        puts(o, "# ⚠ 尾部有 ");
        put_u64(o, st.truncated);
        puts(o, " 条记录被 mileage 截断（内容不完整）\n");
    }
    flush(o);

    /* ── 正文：第二遍走链，逐条一行 ── */
    if (o.rc == 0) {
        (void)walk(hdr, ring, ring_bytes, &render_record, &o, &st);
        flush(o);
    }

    if (out != nullptr) *out = st;
    return (o.rc == 0) ? 0 : -1;
}

} // namespace ringtext
