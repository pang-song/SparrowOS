/**
 * spdb_frontend.cpp — SpDB 以太网 kshell 前端（S1–S3）
 *
 * 设计正本：`Docs/kshell_v2/SPDB_NET_FRONTEND_DRAFT.md` §2/§4/§5/§7/§8。
 *
 * 一轮的帧序固定：
 *   cmd（tester→SUT，单槽）→ run_begin → log × N（打包 + A/B 流水）→
 *   run_end → 可选 busy → finish_cmd。
 *
 * 纪律
 * ----
 *   · 只依赖 `net::device` 与单槽接收；不 include 具体驱动头（装配层在
 *     `src/net/netdev_bringup.cpp`）；
 *   · 非日志帧一帧一 token 立即 `tx_wait_on`；log 帧 A/B ping-pong，
 *     回填前等旧 token，run_end 前等齐；
 *   · 所有多字节字段小端，按偏移用读写助手，不整结构体强转；
 *   · 前端不调 `dev->rx_stop()`（RX 生命周期归 online/offline），只
 *     `spdb_rx_slot_stop()` 注销 sink。
 */
#include "abi/base_types.h"
#include "net/spdb/spdb_frontend.h"

#include "abi/src_loc.h"
#include "arch/x86_64/core_hardwares/rtc.h"   // macro_tm_to_epoch_sec
#include "boot/boot_cfg.h"
#include "boot/boot_cfg_view.h"               // knob_int / knob_text（去中心化取值）
#include "ktime.h"
#include "log/exec_log_slice.h"
#include "log/printk.h"
#include "memory/FreePagesAllocator.h"
#include "memory/main_phyaddr_access_window.h"
#include "net/netdev_bringup.h"
#include "net/spdb/spdb_frame_common.h"
#include "net/spdb/spdb_rx_slot.h"
#include "Scheduler/kthread_abi.h"

namespace {

// ── subtype（与 spdb_frame_common.h 的占号表一致）────────────────
constexpr u16 kSubCmd        = 1;
constexpr u16 kSubLog        = 2;
constexpr u16 kSubRunEnd     = 3;
constexpr u16 kSubConfirmReq = 4;
constexpr u16 kSubConfirmRsp = 5;
constexpr u16 kSubBye        = 7;
constexpr u16 kSubHello      = 8;
constexpr u16 kSubBusy       = 10;
constexpr u16 kSubRunBegin   = 11;

constexpr u16 kEthTypeSpdb   = 0x88B5;
constexpr u16 kEthHeaderLen  = 14;
constexpr u16 kCommonHeadLen = 8;

// TX 页：9014 B 向上取整到页；FreePagesAllocator 的返回值天然物理连续。
constexpr u64 kTxBytes = ((static_cast<u64>(kSpdbMaxL2) + 4095u) / 4096u) * 4096u;

// 单条记录正文上限（与 exec_log_slice / LOG_LINE_MAX 同口径）。
constexpr u16 kLogBodyMax = 1024;

inline void wr16(u8* p, u16 v)
{
    p[0] = static_cast<u8>(v & 0xFFu);
    p[1] = static_cast<u8>((v >> 8) & 0xFFu);
}

inline void wr32(u8* p, u32 v)
{
    p[0] = static_cast<u8>(v & 0xFFu);
    p[1] = static_cast<u8>((v >> 8) & 0xFFu);
    p[2] = static_cast<u8>((v >> 16) & 0xFFu);
    p[3] = static_cast<u8>((v >> 24) & 0xFFu);
}

inline void wr64(u8* p, u64 v)
{
    wr32(p, static_cast<u32>(v & 0xFFFFFFFFull));
    wr32(p + 4, static_cast<u32>(v >> 32));
}

u32 rdtsc_low()
{
    u32 lo = 0, hi = 0;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return lo ^ (hi * 2654435761u);
}

u64 now_mono_us()
{
    return ktime::get_microsecond_stamp();
}

u64 now_epoch_ms()
{
    const macro_tm t = ktime::GetTime_in_os();
    if (t.year < 1970)
        return 0;
    return macro_tm_to_epoch_sec(&t) * 1000ull;
}

u32 bounded_len(const char* s, u32 cap)
{
    if (s == nullptr)
        return 0;
    u32 n = 0;
    while (n < cap && s[n] != '\0')
        ++n;
    return n;
}

bool streq(const char* a, const char* b)
{
    if (a == nullptr || b == nullptr)
        return false;
    u32 i = 0;
    while (a[i] != '\0' && b[i] != '\0') {
        if (a[i] != b[i])
            return false;
        ++i;
    }
    return a[i] == '\0' && b[i] == '\0';
}

bool parse_mac(const char* text, u8 out[6])
{
    if (text == nullptr)
        return false;
    u8 mac[6] = {0};
    for (u32 i = 0; i < 6; ++i) {
        const u32 base = i * 3;
        if (text[base] == '\0' || text[base + 1] == '\0')
            return false;
        auto hex = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        const int hi = hex(text[base]);
        const int lo = hex(text[base + 1]);
        if (hi < 0 || lo < 0)
            return false;
        mac[i] = static_cast<u8>((hi << 4) | lo);
        if (i < 5) {
            if (text[base + 2] != ':')
                return false;
        } else if (text[base + 2] != '\0') {
            return false;   // 17 字符后必须结束
        }
    }
    // 单播、非全零、非广播。
    if ((mac[0] & 0x01u) != 0)
        return false;
    bool all_zero = true;
    bool all_ff = true;
    for (u32 i = 0; i < 6; ++i) {
        if (mac[i] != 0x00) all_zero = false;
        if (mac[i] != 0xFF) all_ff = false;
    }
    if (all_zero || all_ff)
        return false;
    for (u32 i = 0; i < 6; ++i)
        out[i] = mac[i];
    return true;
}

struct tx_slot_t {
    phyaddr_t pa;
    u8*  va;
    u64  token;
    bool      in_flight;
};

struct spdb_ctx_t {
    net::device* dev;
    u8      tester_mac[6];
    u8      station_mac[6];
    u32     nonce;
    u32     run_seq;          ///< 握手后从 1 起
    u32     frame_seq;        ///< 本轮内从 1 起
    u32     run_records;
    u32     last_status;
    u64     run_begin_mono_us;
    tx_slot_t    tx[2];
    u8      log_next;
    bool         log_open;
    u8      log_slot;
    u16     log_payload_off;
    u16     log_record_count;
    bool         tx_allocated;
    u64     tx_rejected;
    // kshell 的 DANGEROUS 确认是「先 emit 一次小 run（[cmd] + awaiting 提示），
    // 再调 front->confirm」。协议要求一轮只有一条 run_end，所以前端必须把
    // 这次小 run 的 run_end 推迟到确认之后，和真正的执行输出合并。
    bool         confirm_hold;
    bool         marker_seen;
};

spdb_ctx_t g_ctx;

enum class init_state_t : u8 { uninit = 0, ok, fail };
init_state_t g_init_state = init_state_t::uninit;
kshell_v2_frontend g_front{};

// ── 帧组装 ────────────────────────────────────────────────────────
// 写以太头 + 公共头 + 子头公共段，返回子头起点（= buf+22）。
u8* eth_begin(u8* buf, u16 subtype, u16 subhead_bytes)
{
    __builtin_memset(buf, 0, kTxBytes);
    for (u32 i = 0; i < 6; ++i) {
        buf[i] = g_ctx.tester_mac[i];
        buf[6 + i] = g_ctx.station_mac[i];
    }
    buf[12] = static_cast<u8>((kEthTypeSpdb >> 8) & 0xFFu);
    buf[13] = static_cast<u8>(kEthTypeSpdb & 0xFFu);

    u8* common = buf + kEthHeaderLen;
    wr16(common + 0, kSpdbMagic);
    wr16(common + 2, kSpdbVersion);
    wr16(common + 4, kCommonHeadLen);
    wr16(common + 6, subtype);

    u8* sh = common + kCommonHeadLen;
    wr16(sh + 0, 1);              // 子协议版本（恒 1）
    wr16(sh + 2, subhead_bytes);  // 子头总长（含 4 B 公共段）
    return sh;
}

u16 frame_len(u16 subhead_bytes, u16 payload_len)
{
    u32 len = static_cast<u32>(kEthHeaderLen) + kCommonHeadLen +
                   subhead_bytes + payload_len;
    if (len < kSpdbFrameMin)
        len = kSpdbFrameMin;
    return static_cast<u16>(len);
}

// ── TX（非日志帧：一帧一 token；日志帧：A/B 流水）──────────────────
bool tx_slot_free(u8 idx)
{
    tx_slot_t& s = g_ctx.tx[idx];
    if (!s.in_flight)
        return true;
    const loc_code_t rc = g_ctx.dev->tx_wait_on(s.token);
    s.in_flight = false;
    return rc == 0;
}

bool tx_slot_submit(u8 idx, u16 len)
{
    if (len < kEthHeaderLen || len > kSpdbMaxL2)
        return false;
    tx_slot_t& s = g_ctx.tx[idx];
    net::frame_descriptor_t d{};
    d.frame_base = s.pa;
    d.len = len;
    u64 token = 0;
    const loc_code_t rc = g_ctx.dev->send_frame_async(&d, 1, &token);
    if (rc != 0) {
        ++g_ctx.tx_rejected;
        return false;
    }
    s.token = token;
    s.in_flight = true;
    return true;
}

bool tx_wait_all()
{
    bool ok = true;
    for (u8 i = 0; i < 2; ++i) {
        if (!tx_slot_free(i))
            ok = false;
    }
    return ok;
}

// 同步发一帧（hello / run_begin / run_end / confirm_req / bye / busy）。
bool tx_send_sync(u16 subhead_bytes, u16 payload_len)
{
    if (!tx_slot_free(0))
        return false;
    if (!tx_slot_submit(0, frame_len(subhead_bytes, payload_len)))
        return false;
    return tx_slot_free(0);
}

bool send_hello(u32 nonce)
{
    u8* sh = eth_begin(g_ctx.tx[0].va, kSubHello, 8);
    wr32(sh + 4, nonce);
    return tx_send_sync(8, 0);
}

bool send_run_begin(const u8* text, u16 text_len, u32 seq,
                    u64 mono_us, u64 epoch_ms)
{
    const u16 bytes = static_cast<u16>(28 + text_len);
    u8* sh = eth_begin(g_ctx.tx[0].va, kSubRunBegin, bytes);
    wr32(sh + 4, seq);
    wr64(sh + 8, mono_us);
    wr64(sh + 16, epoch_ms);
    wr16(sh + 24, text_len);
    wr16(sh + 26, 0);
    if (text_len != 0)
        __builtin_memcpy(sh + 28, text, text_len);
    return tx_send_sync(bytes, 0);
}

bool send_run_end(u32 seq, u64 mono_us, u64 epoch_ms,
                  u32 records, u32 frames, u32 elapsed_ms,
                  u32 status)
{
    u8* sh = eth_begin(g_ctx.tx[0].va, kSubRunEnd, 40);
    wr32(sh + 4, seq);
    wr64(sh + 8, mono_us);
    wr64(sh + 16, epoch_ms);
    wr32(sh + 24, records);
    wr32(sh + 28, frames);
    wr32(sh + 32, elapsed_ms);
    wr32(sh + 36, status);
    return tx_send_sync(40, 0);
}

bool send_busy(u16 dropped, u16 last_status)
{
    u8* sh = eth_begin(g_ctx.tx[0].va, kSubBusy, 8);
    wr16(sh + 4, dropped);
    wr16(sh + 6, last_status);
    return tx_send_sync(8, 0);
}

bool send_confirm_req(const char* name, u16 name_len)
{
    const u16 bytes = static_cast<u16>(8 + name_len);
    u8* sh = eth_begin(g_ctx.tx[0].va, kSubConfirmReq, bytes);
    wr16(sh + 4, name_len);
    wr16(sh + 6, 0);
    if (name_len != 0)
        __builtin_memcpy(sh + 8, name, name_len);
    return tx_send_sync(bytes, 0);
}

bool send_bye(u16 reason, u16 last_status)
{
    u8* sh = eth_begin(g_ctx.tx[0].va, kSubBye, 8);
    wr16(sh + 4, reason);
    wr16(sh + 6, last_status);
    return tx_send_sync(8, 0);
}

// ── log 帧打包（A/B 双缓冲）──────────────────────────────────────
bool log_open()
{
    const u8 idx = g_ctx.log_next;
    if (!tx_slot_free(idx)) {
        g_ctx.log_open = false;
        return false;
    }
    ++g_ctx.frame_seq;
    u8* sh = eth_begin(g_ctx.tx[idx].va, kSubLog, 12);
    wr32(sh + 4, g_ctx.frame_seq);   // frame_seq
    wr16(sh + 8, 0);                 // record_count（close 时回填）
    wr16(sh + 10, 0);
    g_ctx.log_slot = idx;
    g_ctx.log_payload_off = 0;
    g_ctx.log_record_count = 0;
    g_ctx.log_open = true;
    return true;
}

void log_close()
{
    if (!g_ctx.log_open)
        return;
    const u8 idx = g_ctx.log_slot;
    const u16 bytes = static_cast<u16>(12 + g_ctx.log_payload_off);
    u8* sh = g_ctx.tx[idx].va + kEthHeaderLen + kCommonHeadLen;
    wr16(sh + 2, bytes);
    wr16(sh + 8, g_ctx.log_record_count);
    (void)tx_slot_submit(idx, frame_len(bytes, 0));
    g_ctx.log_next ^= 1;
    g_ctx.log_open = false;
}

void log_add(const exec_log_record* rec)
{
    u16 body_len = rec->len;
    if (body_len > kLogBodyMax)
        body_len = kLogBodyMax;
    const u16 need = static_cast<u16>(16 + body_len);

    if (g_ctx.log_open &&
        static_cast<u32>(kEthHeaderLen) + kCommonHeadLen + 12 +
            g_ctx.log_payload_off + need > kSpdbMaxL2) {
        log_close();
    }
    if (!g_ctx.log_open && !log_open())
        return;

    u8* sh = g_ctx.tx[g_ctx.log_slot].va + kEthHeaderLen + kCommonHeadLen;
    u8* e = sh + 12 + g_ctx.log_payload_off;
    wr32(e + 0, rec->seq);
    wr64(e + 4, rec->ts_us);
    wr16(e + 12, body_len);
    e[14] = rec->level;
    e[15] = 0;
    if (body_len != 0 && rec->body != nullptr)
        __builtin_memcpy(e + 16, rec->body, body_len);

    g_ctx.log_payload_off = static_cast<u16>(g_ctx.log_payload_off + need);
    ++g_ctx.log_record_count;
}

bool body_has(const char* body, u16 len, const char* needle)
{
    if (body == nullptr || needle == nullptr)
        return false;
    u32 nl = 0;
    while (needle[nl] != '\0')
        ++nl;
    if (nl == 0 || len < nl)
        return false;
    for (u32 i = 0; i + nl <= len; ++i) {
        u32 k = 0;
        while (k < nl && body[i + k] == needle[k])
            ++k;
        if (k == nl)
            return true;
    }
    return false;
}

// kshell 核心在 DANGEROUS+need_confirm 时先 commit/emit 一次「小 run」
// （正文含 "[kshell_v2] DANGEROUS: <name> — awaiting confirmation"），
// 然后才调 front->confirm。用这条正文当标记：小 run 不结束本轮。
constexpr const char* kDangerMarker = "DANGEROUS:";

void log_visit(const exec_log_record* rec, void*)
{
    if (rec == nullptr)
        return;
    ++g_ctx.run_records;
    if (!g_ctx.marker_seen && body_has(rec->body, rec->len, kDangerMarker))
        g_ctx.marker_seen = true;
    log_add(rec);
}

// ── 握手 / 确认的截止时间轮询 ────────────────────────────────────
bool hexpect_matching(u32 nonce, u64 deadline_us)
{
    while (now_mono_us() < deadline_us) {
        spdb_rx_slot_expect(kSubHello);
        spdb_frame_view_t v{};
        if (spdb_rx_slot_take(&v)) {
            if (v.subtype == kSubHello && v.subhead != nullptr &&
                spdb_rd_le16(v.subhead + 2) >= 8 &&
                spdb_rd_le32(v.subhead + 4) == nonce) {
                // take 已把期待门清空；立刻改成 cmd，把「tester 回完 hello
                // 马上发命令」的窗口压到最小。
                spdb_rx_slot_expect(kSubCmd);
                return true;
            }
        }
        kthread_sleep_hres(5000);   // 5 ms
    }
    return false;
}

bool handshake()
{
    const blob_parser* const cfg = boot_cfg_view();
    int retries    = 5;      // 默认 5 次
    int timeout_ms = 1000;   // 默认 1000 ms
    (void)knob_int(cfg, "spdb.handshake_retries", 0, 100, &retries);
    (void)knob_int(cfg, "spdb.handshake_timeout_ms", 1, 60000, &timeout_ms);

    const u32 attempts =
        retries == 0 ? 1u : static_cast<u32>(retries);
    const u64 timeout_us = static_cast<u64>(timeout_ms) * 1000ull;

    g_ctx.nonce = rdtsc_low();
    for (u32 i = 0; i < attempts; ++i) {
        // 必须在发包**之前**打开期待门：QEMU/tester 可能在 send_frame_async
        // 完成到本线程进入轮询之间就把应答打回来，晚设 expect 会把它丢掉。
        spdb_rx_slot_expect(kSubHello);
        if (!send_hello(g_ctx.nonce)) {
            pr_err("[spdb] hello tx failed (attempt %u)\n", static_cast<unsigned>(i));
            continue;
        }
        const u64 deadline = now_mono_us() + timeout_us;
        if (hexpect_matching(g_ctx.nonce, deadline)) {
            pr_info("[spdb] hello handshake ok (attempt %u nonce=0x%08x)\n",
                    static_cast<unsigned>(i), g_ctx.nonce);
            return true;
        }
    }
    pr_err("[spdb] hello handshake timeout (%u attempts)\n",
           static_cast<unsigned>(attempts));
    return false;
}

// ── frontend 回调 ────────────────────────────────────────────────
int spdb_get_line(void*, char* buf, size_t cap)
{
    if (buf == nullptr || cap == 0)
        return -1;
    if (g_ctx.dev == nullptr || !g_ctx.dev->ready())
        return -1;

    spdb_rx_slot_expect(kSubCmd);
    (void)spdb_rx_slot_wait();
    // wait 被 quiesce 叫醒（offline / rx_stop）且设备已离开 ready：按收摊处理，
    // 不是协议错误。
    if (g_ctx.dev == nullptr || !g_ctx.dev->ready())
        return -1;

    spdb_frame_view_t v{};
    if (!spdb_rx_slot_take(&v))
        return 0;   // quiesce / 无帧
    if (v.subtype != kSubCmd) {
        spdb_rx_slot_finish_cmd();
        return 0;
    }

    // cmd 子头固定 8 B：spdb_parse 只保证公共子头 ≥ 4 B，扫到 +4/+6 之前
    // 必须先确认子头总长 ≥ 8（payload 起点 = subhead + bytes ≥ subhead + 8）。
    if (v.subhead == nullptr || spdb_rd_le16(v.subhead + 2) < 8) {
        spdb_rx_slot_finish_cmd();
        return 0;
    }
    const u16 text_len = spdb_rd_le16(v.subhead + 4);
    if (text_len > v.payload_len) {
        // 子头声明的正文超出载荷 = 坏帧；接收层没有子协议布局知识，
        // 在消费侧丢掉本次命令并重新期待。
        spdb_rx_slot_finish_cmd();
        return 0;
    }

    if (text_len == 0) {
        spdb_rx_slot_finish_cmd();
        return 0;   // 空行：不发 run_begin / run_end
    }

    const u32 seq = g_ctx.run_seq + 1;
    const u64 mono_us = now_mono_us();
    const u64 epoch_ms = now_epoch_ms();

    // run_begin = 接受契约：发不出去就不执行，finish_cmd 等 tester 重发。
    if (!send_run_begin(v.payload, text_len, seq, mono_us, epoch_ms)) {
        spdb_rx_slot_finish_cmd();
        return 0;
    }
    g_ctx.run_seq = seq;
    g_ctx.run_begin_mono_us = mono_us;
    g_ctx.run_records = 0;
    g_ctx.frame_seq = 0;
    g_ctx.log_open = false;
    g_ctx.confirm_hold = false;
    g_ctx.marker_seen = false;

    if (text_len >= cap) {
        // 能走到执行层但正文超行缓冲：不执行，直接以 too_long 收尾。
        (void)send_run_end(seq, mono_us, epoch_ms, 0, 0, 0, 3);
        g_ctx.last_status = 3;
        spdb_rx_slot_finish_cmd();
        return 0;
    }

    __builtin_memcpy(buf, v.payload, text_len);
    buf[text_len] = '\0';
    return static_cast<int>(text_len);
}

bool spdb_confirm(void*, const char* cmd_name)
{
    // 小 run 已经 emit 过（confirm_hold=1）；无论确认结果如何，这里之后
    // 都要把 hold 放掉，让随后的 emit（真 run / 空 run）能发 run_end。
    struct hold_reset {
        ~hold_reset() { g_ctx.confirm_hold = false; }
    } hold_guard;

    if (g_ctx.dev == nullptr || !g_ctx.dev->ready())
        return false;
    const u16 name_len = static_cast<u16>(bounded_len(cmd_name, 4095));

    spdb_rx_slot_expect(kSubConfirmRsp);
    if (!send_confirm_req(cmd_name, name_len))
        return false;

    // 人工确认不能用握手超时（默认 1 s，来不及重敲）。S4 之前固定 65 s：
    // tester 侧 daemon 的 confirm 超时是 60 s，SUT 多等 5 s 避免同刻竞态。
    // S4 再考虑加 spdb.confirm_timeout_ms 键，本次不引入。
    constexpr u64 kConfirmTimeoutUs = 65ull * 1000ull * 1000ull;
    const u64 deadline = now_mono_us() + kConfirmTimeoutUs;

    while (now_mono_us() < deadline) {
        spdb_frame_view_t v{};
        if (spdb_rx_slot_take(&v)) {
            if (v.subtype == kSubConfirmRsp && v.subhead != nullptr &&
                spdb_rd_le16(v.subhead + 2) >= 8) {
                return v.subhead[4] != 0;
            }
            spdb_rx_slot_expect(kSubConfirmRsp);
        }
        kthread_sleep_hres(5000);
    }
    return false;   // 无响应按拒绝
}

void spdb_emit_one_run(void*, const exec_log_slice* run)
{
    if (g_ctx.dev == nullptr || run == nullptr)
        return;

    // 计数在 get_line 的 run_begin 之后已经清零；这里**不能**重置：
    // DANGEROUS 命令会有「确认前小 run + 确认后真 run」两次 emit，
    // 两次的记录/帧号必须累计到同一条 run_end 上。
    g_ctx.marker_seen = false;
    run->for_each(log_visit, nullptr);
    if (g_ctx.log_open)
        log_close();

    // 小 run（危险命令的 waiting 提示）：日志照发，但不发 run_end，也不
    // finish_cmd —— 本轮还在等 confirm_rsp。
    if (g_ctx.marker_seen && !g_ctx.confirm_hold) {
        g_ctx.confirm_hold = true;
        (void)tx_wait_all();
        return;
    }

    // run_end 是本轮最后一帧：先等齐所有 log 帧的 token。
    (void)tx_wait_all();

    const u64 end_us = now_mono_us();
    const u64 epoch_ms = now_epoch_ms();
    u32 elapsed_ms = 0;
    if (end_us >= g_ctx.run_begin_mono_us)
        elapsed_ms = static_cast<u32>((end_us - g_ctx.run_begin_mono_us) / 1000ull);

    g_ctx.last_status = 0;
    (void)send_run_end(g_ctx.run_seq, end_us, epoch_ms, g_ctx.run_records,
                       g_ctx.frame_seq, elapsed_ms, 0);

    const u32 dropped = spdb_rx_slot_take_busy();
    if (dropped != 0)
        (void)send_busy(static_cast<u16>(dropped),
                        static_cast<u16>(g_ctx.last_status));

    g_ctx.confirm_hold = false;
    g_ctx.marker_seen = false;
    spdb_rx_slot_finish_cmd();
}

void spdb_on_end(void*)
{
    net::device* dev = g_ctx.dev;
    if (dev != nullptr && dev->ready())
        (void)send_bye(0, static_cast<u16>(g_ctx.last_status));

    (void)spdb_rx_slot_stop();
    // 注销 sink 之后才释放 claim：之后 kshell 命令可以重新接管设备。
    if (dev != nullptr)
        netdev::release(dev->name());

    if (g_ctx.tx_allocated) {
        for (u8 i = 0; i < 2; ++i) {
            if (g_ctx.tx[i].pa != 0)
                (void)FreePagesAllocator::free(g_ctx.tx[i].pa, kTxBytes);
            g_ctx.tx[i].pa = 0;
            g_ctx.tx[i].va = nullptr;
            g_ctx.tx[i].in_flight = false;
        }
        g_ctx.tx_allocated = false;
    }
}

const char* spdb_position(void*)
{
    return nullptr;
}

void free_tx_pages();

bool alloc_tx_pages()
{
    g_ctx.tx_allocated = true;   // 让失败路径能回滚已经分配的那一块
    for (u8 i = 0; i < 2; ++i) {
        buddy_alloc_params params = BUDDY_ALLOC_DEFAULT_FLAG;
        params.align_log2 = 12;
        phyaddr_t pa = 0;
        int alloc_rc = FreePagesAllocator::alloc(kTxBytes, params, page_state_t::kernel_pinned, &pa);
        if (pa == 0 || alloc_rc < 0) {
            pr_err("[spdb] tx page %u alloc failed\n", static_cast<unsigned>(i));
            free_tx_pages();
            return false;
        }
        g_ctx.tx[i].pa = pa;
        g_ctx.tx[i].va = reinterpret_cast<u8*>(
            static_cast<uintptr_t>(PHYACC_VA(pa)));
        g_ctx.tx[i].token = 0;
        g_ctx.tx[i].in_flight = false;
    }
    return true;
}

void free_tx_pages()
{
    if (!g_ctx.tx_allocated)
        return;
    for (u8 i = 0; i < 2; ++i) {
        if (g_ctx.tx[i].pa != 0)
            (void)FreePagesAllocator::free(g_ctx.tx[i].pa, kTxBytes);
        g_ctx.tx[i].pa = 0;
        g_ctx.tx[i].va = nullptr;
        g_ctx.tx[i].in_flight = false;
    }
    g_ctx.tx_allocated = false;
}

bool build_frontend()
{
    // ① 三键互锁。配置就地取值：frontend 默认 4（script），驱动/MAC 默认空。
    const blob_parser* const cfg = boot_cfg_view();
    int frontend = 4;
    (void)knob_int(cfg, "kshell.frontend", 0, 4, &frontend);
    if (frontend != 2) {
        pr_err("[spdb] frontend not selected (kshell.frontend=%d)\n", frontend);
        return false;
    }
    char driver[BOOT_CFG_TEXT_STR_MAX + 1] = { 0 };
    (void)knob_text(cfg, "spdb.nic.driver", driver, sizeof(driver));
    if (!streq(driver, "e1000e") && !streq(driver, "r8169")) {
        pr_err("[spdb] invalid spdb.nic.driver '%s'\n", driver);
        return false;
    }
    u8 tester_mac[6] = {0};
    char    mac_text[BOOT_CFG_TEXT_STR_MAX + 1] = { 0 };
    (void)knob_text(cfg, "spdb.tester.mac", mac_text, sizeof(mac_text));
    if (!parse_mac(mac_text, tester_mac)) {
        pr_err("[spdb] invalid spdb.tester.mac '%s'\n", mac_text);
        return false;
    }

    // ② 装配上电（失败原因由 netdev_bringup 落日志）。
    net::device* dev = netdev::bring_up(driver);
    if (dev == nullptr) {
        pr_err("[spdb] netdev bring_up('%s') failed\n", driver);
        return false;
    }
    if (!dev->ready()) {
        pr_err("[spdb] %s not ready after bring_up\n", dev->name());
        netdev::release(driver);
        return false;
    }

    // ③ RX 幂等启动 + 单槽 sink。
    if (dev->rx_start() != 0) {
        pr_err("[spdb] %s rx_start failed\n", dev->name());
        netdev::release(driver);
        return false;
    }
    if (spdb_rx_slot_start(dev) != 0) {
        pr_err("[spdb] rx_slot_start failed\n");
        netdev::release(driver);
        return false;
    }

    // ④ 站 MAC + 与 tester MAC 区分。
    __builtin_memset(static_cast<void*>(&g_ctx), 0, sizeof(g_ctx));
    g_ctx.dev = dev;
    for (u32 i = 0; i < 6; ++i)
        g_ctx.tester_mac[i] = tester_mac[i];
    if (!dev->station_mac(g_ctx.station_mac)) {
        pr_err("[spdb] station_mac unavailable\n");
        (void)spdb_rx_slot_stop();
        netdev::release(driver);
        return false;
    }
    bool same = true;
    for (u32 i = 0; i < 6; ++i) {
        if (g_ctx.station_mac[i] != g_ctx.tester_mac[i])
            same = false;
    }
    if (same) {
        pr_err("[spdb] tester mac equals station mac\n");
        (void)spdb_rx_slot_stop();
        netdev::release(driver);
        return false;
    }
    pr_info("[spdb] dev=%s tester=%02x:%02x:%02x:%02x:%02x:%02x "
            "station=%02x:%02x:%02x:%02x:%02x:%02x link=%u speed=%u\n",
            dev->name(),
            g_ctx.tester_mac[0], g_ctx.tester_mac[1], g_ctx.tester_mac[2],
            g_ctx.tester_mac[3], g_ctx.tester_mac[4], g_ctx.tester_mac[5],
            g_ctx.station_mac[0], g_ctx.station_mac[1], g_ctx.station_mac[2],
            g_ctx.station_mac[3], g_ctx.station_mac[4], g_ctx.station_mac[5],
            dev->link_up() ? 1u : 0u,
            static_cast<unsigned>(dev->link_speed_mbps()));

    // ⑤ TX 页 → hello 握手。
    if (!alloc_tx_pages()) {
        (void)spdb_rx_slot_stop();
        free_tx_pages();
        netdev::release(driver);
        return false;
    }
    if (!handshake()) {
        (void)spdb_rx_slot_stop();
        free_tx_pages();
        netdev::release(driver);
        return false;
    }

    g_ctx.run_seq = 0;
    g_ctx.last_status = 0;
    g_ctx.log_next = 0;
    // 握手成功到 get_line 之间有一小段窗口：先把期待门设为 cmd，避免 tester
    // 读完 hello 立刻发来的第一条命令被当成「未期待的帧」丢掉。
    spdb_rx_slot_expect(kSubCmd);

    g_front.in_ctx = &g_ctx;
    g_front.get_line = spdb_get_line;
    g_front.confirm = spdb_confirm;
    g_front.out_ctx = &g_ctx;
    g_front.emit_one_run = spdb_emit_one_run;
    g_front.name = "spdb_net";
    g_front.position = spdb_position;
    g_front.on_end = spdb_on_end;
    return true;
}

}  // namespace

const kshell_v2_frontend* kshell_v2_spdb_frontend()
{
    if (g_init_state == init_state_t::uninit) {
        g_init_state = build_frontend() ? init_state_t::ok : init_state_t::fail;
    }
    return g_init_state == init_state_t::ok ? &g_front : nullptr;
}
