/**
 * rfs_log_backend.cpp — 日志卷状态机 + 文本落盘实现（M3）
 *
 * 顺序契约（草案 §2.7 / §7.1）：
 *   ① 读 blob（失败 → DISABLED，不碰设备）
 *   ② 三 UUID 守卫（命中 → REFUSED_SHARED_VOLUME，**零设备 I/O**）
 *   ③ mount_volume_by_uuid()（唯一一份按 UUID 找卷实现，KR-23）
 *   ④ 实际 SB UUID 复查（第二道闸，防配置与盘面漂移）
 *   ⑤ 建 /sparrowOS_logs/（失败退卷根 + dir_fallback）
 *   ⑥ volume_hold(kshell_log)（KR-20：reset 之前 umount 一律被拒）
 *   ⑦ 建 / 开 `kshell_log_<salt>.txt` + 句柄钉（M3，KR-05/KR-21）
 *   ⑧ `C = P`（只记录就绪之后的记录）
 *
 * 文本 drain（§5.2）：消费游标 C 永远指向一条完整记录的开头；drain 在 C 处
 * 读 17B 头 → 取 body（允许跨环尾）→ 渲染成
 * `[<ts_us>] [<seq>] [<LEVEL  >] <body>\n` → pwrite 到文件末尾 → C 前进。
 * 生产者（kshell 会话环）在每条记录入环前调用 `rfs_log_ring_guard()`，
 * 由本层决定"先 drain 腾空间"还是"拒绝本条"（KR-07 无疏漏）。
 *
 * 提交（M4，§5.3）：`sync → close → sync → reopen`。`close()` 是 inode 的
 * 唯一提交点，所以 flush 会更换句柄号；卷租约与文件名不变。关机的收尾顺序
 * 见 §7.3：drain → commit（不 reopen）→ 释放句柄钉 → 释放卷租约 → umount。
 *
 * kglog（§4.2）是独立落点：全局内核环（`kernel_ring()`）经 `snapshot_valid()`
 * 在环锁内拷贝快照，再按 `[88B leave_with_log_header][环有效前缀]` 瞬时写盘，
 * 不取租约、不钉句柄、不参与 P/C；`close()` 即提交点。快照与活环解耦，
 * 写者继续写不会让本次转储撕裂。
 */
#include "rfs_log_backend.h"

#include <stdarg.h>

#include "abi/boot_cfg_blob.h"                  // BOOT_CFG_BLOB_MAX_BYTES
#include "abi/panic_v2.h"                       // panic_bbs_t
#include "boot/panic_v2.h"                      // panic_v2_bbs()
#include "boot_blob_praser.hpp"                 // find_by_key / get_uuid
#include "init/ravenfs/rfs_platform.h"          // platform_time_now（salt 用墙钟）
#include "init/util/leave_with_log.h"           // leave_with_log_header（kglog 88B 头）
#include "kcirclebufflogMgr.h"                  // DmesgRingBuffer_v2 / log_record_head_t
#include "log/init_printk.h"                    // kernel_ring()（kglog 的全局环）
#include "log/printk.h"                         // klog::printk
#include "boot/platform_facts.h"                // boot_salt_kernel（init 冻结的启动盐）
#include "log/vprintkv2.h"                      // klog::vprintkv2
#include "memory/FreePagesAllocator.h"          // kglog 快照暂存按需分配
#include "memory/main_phyaddr_access_window.h"  // PHYACC_VA
#include "rfs_trimmed_handles.h"                // 1024 槽句柄表（KR-21 句柄钉）
#include "util/OS_utils.h"                      // strcmp_in_kernel
#include "util/uuid.h"

namespace rfs_log {

using namespace rfs_trimmed;

// ── 日志路径占用计数（2026-12-07 实机 panic 事故后补）───────────────
//
// 用途：panic 路径想「把 kshell 环 drain+commit 到卷上」时，必须先确认
// **没有任何核正在日志路径里**。否则可能出现两种死法：
//   · 本核就是在日志/NVMe 路径上 panic 的（比如 drain 时 I/O 超时），
//     panic 里再进一次 = 同一把锁自锁；
//   · 别的核正持着日志层的锁被 panic 门闩停住，赢家等它 = 永久卡死，
//     连转储都跑不出来。
// 计数为 0 才允许 panic 侧落盘；宁可丢一段文本，绝不丢转储。
static uint32_t g_log_path_busy = 0;

struct log_path_guard
{
    log_path_guard()  { __atomic_fetch_add(&g_log_path_busy, 1, __ATOMIC_RELAXED); }
    ~log_path_guard() { __atomic_fetch_sub(&g_log_path_busy, 1, __ATOMIC_RELAXED); }
    log_path_guard(const log_path_guard&) = delete;
    log_path_guard& operator=(const log_path_guard&) = delete;
};

namespace {

constexpr const char* kTargetKey = "kshell_log.target_uuid";
constexpr const char* kInitKey   = "init.leave_with_log.target_partition_uuid";
constexpr const char* kPanicKey  = "panic.dump.target_volume_uuid";
constexpr const char* kLogDir    = "/sparrowOS_logs";

constexpr uint32_t kRecHeadBytes = 17;      ///< log_record_head_t（packed）
constexpr uint8_t  kRecMagic1    = LOG_REC_MAGIC1;
constexpr uint8_t  kRecMagic2    = LOG_REC_MAGIC2;
constexpr uint32_t kTextChunk    = 512;     ///< drain 的流式输出块（NR-06）

constexpr const char* kLevelNames[6] = {
    "INVALID", "INFO", "NOTICE", "WARNING", "ERROR", "FATAL"
};

status_view g_status;          // 零初始化（禁全局构造函数，宪法 §3.4）
bool        g_cfg_loaded = false;
bool        g_probed     = false;
uint8_t     g_init_uuid[16];
uint8_t     g_panic_uuid[16];
uint8_t     g_target_uuid[16];

// ── M3：环 / 文件 / 游标（单线程，无锁；只有 kshell 线程使用）──────────
DmesgRingBuffer_v2* g_ring = nullptr;   ///< 借入，不拥有
uint64_t g_c_mileage = 0;               ///< 消费里程（下一条未落盘记录起点）
uint64_t g_handle    = 0;               ///< 钉住的日志文件句柄；0 = 无
uint32_t g_vol_index = 0;               ///< volume_slot 下标
bool     g_file_open = false;
bool     g_file_established = false;    ///< 本 boot 已经成功建/开过一次
uint64_t g_file_off  = 0;               ///< 文件逻辑 EOF（追加偏移）
uint64_t g_records_written = 0;
uint64_t g_records_dropped = 0;
uint64_t g_records_before_ready = 0;

bool     g_salt_ready = false;
uint64_t g_salt_value = 0;
char     g_salt_text[24] = {};
char     g_file_path[96] = {};
char     g_text[kTextChunk];

/// `default_kglog_path` 的静态落点（§4.2：指向静态缓冲，禁全局构造函数）。
char g_kglog_default[96] = {};

// kglog 快照暂存不再常驻 BSS：dump_kernel_ring_file() 每次按环的 buffSize
// 向 FPA 精确分配，用完立即归还。旧实现是一块 2 MiB 静态数组，与
// INIT_RING_SIZE 硬耦合且常驻占用；取证命令本就低频，按需分配更省。
// 缓冲来源是物理页，访问一律经 PHYACC_VA(pa)。

void copy_str(char* dst, uint32_t cap, const char* src)
{
    if (dst == nullptr || cap == 0) return;
    uint32_t i = 0;
    if (src != nullptr) {
        while (i + 1 < cap && src[i] != '\0') {
            dst[i] = src[i];
            ++i;
        }
    }
    dst[i] = '\0';
}

/// 具名前缀判断（例如全部 `mount_rc_*` 收口到 sb_corrupt）。
bool has_prefix(const char* s, const char* prefix)
{
    const uint32_t n = (uint32_t)strlen_in_kernel(prefix);
    return strncmp_in_kernel(s, prefix, n) == 0;
}

void set_text(char* dst, uint32_t cap, const char* fmt, ...)
{
    if (dst == nullptr || cap == 0) return;
    va_list ap;
    va_start(ap, fmt);
    const uint64_t packed =
        klog::vprintkv2(fmt, ap, dst, cap);
    va_end(ap);
    uint32_t n = (uint32_t)(packed & 0xFFFFFFFFull);
    if (n >= cap) n = cap - 1;
    dst[n] = '\0';
}

inline uint64_t align8(uint64_t v) { return (v + 7ull) & ~7ull; }

/// 清掉一次探测可能留下的运行期字段（配置 / 环 / salt 保留）。
void reset_runtime()
{
    g_status.conflict[0] = '\0';
    g_status.reason[0]   = '\0';
    g_status.detail[0]   = '\0';
    g_status.letter      = 0;
    g_status.win_name[0] = '\0';
    g_status.label[0]    = '\0';
    g_status.uuid[0]     = '\0';
    g_status.dir[0]      = '\0';
    g_status.dir_fallback = false;
    g_status.hold        = hold_owner::none;
    g_status.candidates  = 0;
    g_status.file_open   = false;
    g_status.file_path[0] = '\0';
    g_status.file_size   = 0;
    g_status.handle      = 0;
}

/// 一个键：absent 看 find_by_key，invalid 看 get_uuid（§2.7 第 2 条）。
/// 成功时把 16 字节写进 out，文本（规范大小写）写进 text_out（可空）。
cfg_key read_uuid_key(blob_praser& cfg, const char* key,
                      uint8_t out[16], char* text_out, uint32_t text_cap)
{
    if (text_out != nullptr && text_cap != 0) text_out[0] = '\0';
    if (cfg.find_by_key(key) == nullptr) return cfg_key::absent;

    blob_uuid u{};
    if (!blob_praser::get_uuid(cfg, key, &u)) return cfg_key::invalid;
    if (uuid::is_zero(u.bytes)) return cfg_key::invalid;  // 全零 = 未配置

    for (uint32_t i = 0; i < 16; ++i) out[i] = u.bytes[i];
    if (text_out != nullptr && text_cap != 0) {
        char text[37];
        uuid::format_text(out, text);
        copy_str(text_out, text_cap, text);
    }
    return cfg_key::ok;
}

/// 读 `/boot.cfg.blob`（与 boot_cfg_load 同一段 PA，不复制字节）。
void load_config()
{
    if (g_cfg_loaded) return;
    g_cfg_loaded = true;

    g_status.cfg = config_view{};
    g_status.cfg.blob_status = (int)blob_praser::prase_status::err_argument;

    const panic_bbs_t* bbs = panic_v2_bbs();
    if (bbs == nullptr) return;

    const uint64_t pa = bbs->boot_cfg_pa;
    const uint32_t sz = bbs->boot_cfg_size;
    if (pa == 0 || sz == 0 || sz > BOOT_CFG_BLOB_MAX_BYTES) return;
    const uint64_t end = pa + sz;
    if (end < pa || end > bbs->dram_top) return;   // 不在本世界物理窗口内

    int rc = 0;
    blob_praser cfg(
        reinterpret_cast<const boot_cfg_blob_header*>(PHYACC_VA(pa)), &rc);
    g_status.cfg.blob_status = rc;
    if (!cfg.ok()) return;                           // 键一律 absent

    g_status.cfg.target = read_uuid_key(
        cfg, kTargetKey, g_target_uuid,
        g_status.cfg.target_text, sizeof(g_status.cfg.target_text));
    g_status.cfg.init = read_uuid_key(
        cfg, kInitKey, g_init_uuid, nullptr, 0);
    g_status.cfg.panic = read_uuid_key(
        cfg, kPanicKey, g_panic_uuid, nullptr, 0);
}

/// 守卫：目标 UUID 与 init / panic 逐一比较（16 字节，不看开关，§2.7 第 3 条）。
/// 命中时写 conflict 并返回 true。
bool guard_hit(const uint8_t target[16], const char* where)
{
    const bool hit_init  = (g_status.cfg.init == cfg_key::ok) &&
                           uuid::equal(target, g_init_uuid);
    const bool hit_panic = (g_status.cfg.panic == cfg_key::ok) &&
                           uuid::equal(target, g_panic_uuid);
    if (!hit_init && !hit_panic) return false;

    if (hit_init && hit_panic) copy_str(g_status.conflict,
                                        sizeof(g_status.conflict), "both");
    else if (hit_init)         copy_str(g_status.conflict,
                                        sizeof(g_status.conflict), "init");
    else                       copy_str(g_status.conflict,
                                        sizeof(g_status.conflict), "panic");
    if (where != nullptr) copy_str(g_status.detail,
                                   sizeof(g_status.detail), where);
    return true;
}

// ════════════════════════════════════════════════════════════════════
// M3：salt / 文件 / drain
// ════════════════════════════════════════════════════════════════════

void format_salt()
{
    char t[24];
    uint32_t n = 0;
    uint64_t v = g_salt_value;
    if (v == 0) {
        t[n++] = '0';
    } else {
        char rev[24];
        uint32_t k = 0;
        const char* hex = "0123456789abcdef";
        while (v != 0 && k < sizeof(rev)) {
            rev[k++] = hex[(uint32_t)(v & 0xF)];
            v >>= 4;
        }
        while (k > 0) t[n++] = rev[--k];
    }
    t[n] = '\0';
    copy_str(g_salt_text, sizeof(g_salt_text), t);
}

/// salt = init 冻结的启动盐（boot_salt 资产），三端共用同一串文本。
/// 只认一次：同一 boot 内挂载重挂必须续写同名文件。
/// 资产缺失（老 init / 认领失败）才退回墙钟微秒 hex —— 迁移期兜底。
void ensure_salt()
{
    if (g_salt_ready) return;
    g_salt_ready = true;

    const boot_salt_t* bs = boot_salt_kernel();
    if (boot_salt_is_usable(bs)) {
        copy_str(g_salt_text, sizeof(g_salt_text), bs->text);
        return;
    }

    wall_clock_point_t wc{};
    rfs::platform_time_now(&wc);
    if (wc.posix_s != 0) {
        g_salt_value = wc.posix_s * 1000000ull +
                       (uint64_t)(wc.nanoseconds / 1000u);
    } else {
        g_salt_value = 0;
    }
    format_salt();
}

/// `<dir>/kshell_log_<salt>.txt`；dir == "/" 时不产生双斜杠。
bool build_file_path(const char* dir, uint32_t cap)
{
    char name[64];
    set_text(name, sizeof(name), "kshell_log_%s.txt", g_salt_text);

    uint32_t n = 0;
    const char* d = (dir != nullptr && dir[0] != '\0') ? dir : "/";
    while (d[n] != '\0' && n + 1 < cap) {
        g_file_path[n] = d[n];
        ++n;
    }
    if (n == 0 || g_file_path[n - 1] != '/') {
        if (n + 1 >= cap) return false;
        g_file_path[n++] = '/';
    }
    for (uint32_t i = 0; name[i] != '\0'; ++i) {
        if (n + 1 >= cap) return false;
        g_file_path[n++] = name[i];
    }
    g_file_path[n] = '\0';
    return true;
}

/// entity 没有 stat：size = lseek(cur) → lseek(end) → lseek(set, cur)。
bool file_size(ravenfs_entity_t* fs, living_file_t f, int64_t* out)
{
    const int64_t cur = fs->lseek(f, 0, ravenfs_entity_t::seek_cur);
    if (cur < 0) return false;
    const int64_t end = fs->lseek(f, 0, ravenfs_entity_t::seek_end);
    if (end < 0) {
        fs->lseek(f, cur, ravenfs_entity_t::seek_set);
        return false;
    }
    if (fs->lseek(f, cur, ravenfs_entity_t::seek_set) < 0) return false;
    *out = end;
    return true;
}

/// 进入 IO_ERROR（终态）：保留已取得的租约/句柄，等 shutdown 收尾（M4）。
bool fail_io(const char* reason, const char* detail)
{
    g_status.state = log_state::io_error;
    copy_str(g_status.reason, sizeof(g_status.reason), reason);
    if (detail != nullptr) {
        copy_str(g_status.detail, sizeof(g_status.detail), detail);
    }
    return false;
}

/// 一段流式文本输出：攒到 kTextChunk 就 pwrite，避免整条记录入内存（NR-06）。
struct text_out {
    ravenfs_entity_t* fs;
    living_file_t     file;
    uint64_t          off;
    uint32_t          n;
    bool              ok;
    char              buf[kTextChunk];
};

void out_flush(text_out& o)
{
    if (!o.ok || o.n == 0) return;
    const int64_t w = o.fs->pwrite(o.file, o.buf, o.n, o.off);
    if (w < 0 || (uint64_t)w != o.n) {
        o.ok = false;
        return;
    }
    o.off += o.n;
    o.n = 0;
}

void out_put(text_out& o, const char* p, uint32_t n)
{
    while (o.ok && n > 0) {
        if (o.n == kTextChunk) out_flush(o);
        if (!o.ok) return;
        const uint32_t room = kTextChunk - o.n;
        const uint32_t take = (n < room) ? n : room;
        for (uint32_t i = 0; i < take; ++i) o.buf[o.n++] = p[i];
        p += take;
        n -= take;
    }
}

void out_c(text_out& o, char c) { out_put(o, &c, 1); }

void out_str(text_out& o, const char* s)
{
    uint32_t n = 0;
    while (s[n] != '\0') ++n;
    out_put(o, s, n);
}

void out_u64(text_out& o, uint64_t v)
{
    char t[24];
    uint32_t k = 0;
    if (v == 0) t[k++] = '0';
    while (v != 0) { t[k++] = (char)('0' + (uint32_t)(v % 10)); v /= 10; }
    while (k > 0) out_c(o, t[--k]);
}

/// level 名字左对齐到 7 列（与 logtext.py / ring_log_text 同口径）。
void out_level(text_out& o, uint8_t level)
{
    const char* s = (level < 6) ? kLevelNames[level] : "UNKNOWN";
    uint32_t n = 0;
    while (s[n] != '\0') ++n;
    out_put(o, s, n);
    for (uint32_t i = n; i < 7; ++i) out_c(o, ' ');
}

/// 环内一条记录（body 可能跨环尾，所以是两段）。
struct ring_rec {
    uint64_t next;      ///< 下一条记录的里程（= 本条 body 结束处）
    uint32_t seq;
    uint64_t ts_us;
    uint8_t  level;
    const uint8_t* b1;
    uint32_t n1;
    const uint8_t* b2;
    uint32_t n2;
};

/// 在里程 mile 处读一条完整记录。C 由生产者保证落在记录开头，读不到头
/// （magic / 长度非法）即视为失步，调用方置 IO_ERROR。
bool ring_read(uint64_t mile, ring_rec& r)
{
    if (g_ring == nullptr) return false;
    const DmesgRingBuffer_soul* soul = g_ring->get_soul();
    if (soul->buff == nullptr || soul->buffSize <= kRecHeadBytes) return false;

    const uint64_t size = soul->buffSize;
    const uint8_t* buf = static_cast<const uint8_t*>(soul->buff);
    const uint64_t base = align8(mile);
    const uint64_t pos = base % size;

    // 生产者不会让记录头跨环尾（record_add 会先跳到下一圈圈首）。
    if (pos + kRecHeadBytes > size) return false;

    log_record_head_t h{};
    uint8_t* hp = reinterpret_cast<uint8_t*>(&h);
    for (uint32_t i = 0; i < kRecHeadBytes; ++i) hp[i] = buf[pos + i];

    if (h.magic1 != kRecMagic1 || h.magic2 != kRecMagic2) return false;
    if (h.len > size - kRecHeadBytes) return false;

    const uint64_t body_base = base + kRecHeadBytes;
    const uint64_t bpos = body_base % size;
    const uint64_t room = size - bpos;

    r.next   = body_base + h.len;
    r.seq    = h.record_seq;
    r.ts_us  = h.ts_us;
    r.level  = h.level;
    r.b1     = buf + bpos;
    r.n1     = (uint32_t)((h.len < room) ? h.len : room);
    r.b2     = buf;
    r.n2     = (uint32_t)(h.len - r.n1);
    return true;
}

/// 逐条渲染 `[ts] [seq] [LEVEL  ] body\n`。body 里的 CR 丢弃、NUL 显式化；
/// 只有 body 末尾没有换行时才补一个，保证"一条记录一行"。
void render_rec(text_out& o, const ring_rec& r)
{
    out_c(o, '['); out_u64(o, r.ts_us);
    out_str(o, "] ["); out_u64(o, r.seq);
    out_str(o, "] ["); out_level(o, r.level);
    out_str(o, "] ");

    char last = '\0';
    for (uint32_t seg = 0; seg < 2 && o.ok; ++seg) {
        const uint8_t* p = (seg == 0) ? r.b1 : r.b2;
        const uint32_t n = (seg == 0) ? r.n1 : r.n2;
        for (uint32_t i = 0; i < n && o.ok; ++i) {
            const uint8_t c = p[i];
            if (c == '\r') continue;
            if (c == 0) { out_str(o, "\\0"); last = '0'; continue; }
            out_c(o, (char)c);
            last = (char)c;
        }
    }
    if (o.ok && last != '\n') out_c(o, '\n');
    out_flush(o);
}

/// 把 C..P 的原始记录全部渲染落盘。失败保持 C 不动并置 IO_ERROR（§5.2）。
bool drain_now()
{
    log_path_guard clip_guard;   // 见 g_log_path_busy：panic 侧落盘的门槛
    if (g_status.state != log_state::ready || !g_file_open || g_ring == nullptr) {
        return true;
    }

    const DmesgRingBuffer_soul* soul = g_ring->get_soul();
    const uint64_t p_end = soul->accumulate_mileage;
    if (g_c_mileage >= p_end) return true;

    handle_slot* hs = nullptr;
    if (handle_lookup(g_handle, &hs) != handle_state::ok) {
        return fail_io("handle_stale", "drain");
    }
    volume_slot* vs = volume_by_index(g_vol_index);
    if (vs == nullptr || vs->state != vol_state::mounted || vs->fs == nullptr) {
        return fail_io("volume_gone", "drain");
    }

    text_out o{};
    o.fs   = vs->fs;
    o.file = hs->file;
    o.off  = g_file_off;
    o.ok   = true;

    while (g_c_mileage < p_end && o.ok) {
        ring_rec r{};
        if (!ring_read(g_c_mileage, r)) {
            return fail_io("ring_desync", "magic_or_len");
        }
        render_rec(o, r);
        if (!o.ok) break;
        g_c_mileage = r.next;
        ++g_records_written;
    }
    if (!o.ok) {
        return fail_io("pwrite", "drain");
    }

    g_file_off = o.off;
    return true;
}

/// `<letter>:<dir>/kglog.bin`（§4.2 D14：默认借用 kshell_log 的卷与目录）。
/// dir 退卷根时自然成为 `<letter>:/kglog.bin`，不产生双斜杠。
void set_default_kglog_path(char letter)
{
    const char* dir = (g_status.dir[0] != '\0') ? g_status.dir : "/";
    const uint32_t n = (uint32_t)strlen_in_kernel(dir);
    const bool slash = (n > 0 && dir[n - 1] == '/');
    set_text(g_kglog_default, sizeof(g_kglog_default),
             slash ? "%c:%skglog.bin" : "%c:%s/kglog.bin", letter, dir);
    default_kglog_path = g_kglog_default;
}

/// 打开 / 创建本 boot 的日志文件，并把句柄纳入 1024 槽表后钉住。
/// 任何失败自行回滚已取得的句柄；调用方负责回滚卷租约。
///
/// 撞名策略（设计方 2026-11-26 拍板）：kernel 日志可以多次写入，**放弃撞名
/// 探测**——salt 与上次 boot 相同（罕见）时直接 truncate 覆盖旧文件，而不是
/// 换 salt 重试。这比加一套 +1 逻辑划算。同 boot 内重挂（g_file_established）
/// 仍续写，不截断。
bool open_log_file(volume_slot* vs)
{
    ensure_salt();
    ravenfs_entity_t* fs = vs->fs;
    if (fs == nullptr) return fail_io("volume_gone", "open");

    if (!build_file_path(g_status.dir, sizeof(g_file_path))) {
        return fail_io("path_too_long", "file_name");
    }

    living_file_t f = fs->open(g_file_path);
    if (f.err < 0) {
        return fail_io("file_open", rc_name(-f.err));
    }

    int64_t size = -1;
    if (!file_size(fs, f, &size)) {
        fs->close(f);
        return fail_io("file_size", "lseek");
    }

    // 本次 boot 首次打开且目标已有内容：撞名 → 覆盖（不换 salt）。
    if (!g_file_established && size != 0) {
        const int trc = fs->truncate(f, 0);
        if (trc < 0) {
            fs->close(f);
            return fail_io("truncate", rc_name(trc));
        }
        size = 0;
    }

    uint32_t slot_index = 0;
    if (!handle_find_free_slot(&slot_index)) {
        fs->close(f);
        return fail_io("handle_table_full", "open");
    }

    uint64_t h = 0;
    if (handle_alloc(slot_index, (uint32_t)(vs->letter - 'A'), f,
                     g_file_path, &h) != handle_state::ok) {
        fs->close(f);
        return fail_io("handle_table_full", "open");
    }
    ++vs->open_handles;

    if (handle_hold(h, hold_owner::kshell_log) != handle_state::ok) {
        handle_free(h);
        if (vs->open_handles > 0) --vs->open_handles;
        fs->close(f);
        return fail_io("handle_hold", "open");
    }

    g_handle    = h;
    g_vol_index = (uint32_t)(vs->letter - 'A');
    g_file_open = true;
    g_file_off  = (size > 0) ? (uint64_t)size : 0;

    // 落盘起点行直接写文件（不是环记录，不占 P/C）：它是本 boot 的分界，
    // 同时把 salt / 卷 / 目录固定成可回读的元数据。
    char line[kTextChunk];
    set_text(line, sizeof(line),
             "# kshell_log start salt=%s vol=%s dir=%s ts=%llu\n",
             g_salt_text, vs->uuid, g_status.dir,
             (unsigned long long)now_ts_us());
    const int64_t n = fs->pwrite(f, line, (uint64_t)strlen_in_kernel(line),
                                 g_file_off);
    if (n < 0) {
        handle_release(h, hold_owner::kshell_log);
        handle_free(h);
        if (vs->open_handles > 0) --vs->open_handles;
        fs->close(f);
        g_file_open = false;
        g_handle = 0;
        return fail_io("file_write", rc_name(-(int)n));
    }
    g_file_off += (uint64_t)n;

    // C = P：只记录就绪之后的原始记录（§7.1 第 4 条）。
    if (g_ring != nullptr) {
        g_c_mileage = g_ring->get_soul()->accumulate_mileage;
    } else {
        g_c_mileage = 0;
    }

    g_file_established = true;
    g_status.file_open = true;
    g_status.file_size = g_file_off;
    g_status.handle    = g_handle;
    copy_str(g_status.salt, sizeof(g_status.salt), g_salt_text);
    copy_str(g_status.file_path, sizeof(g_status.file_path), g_file_path);
    set_default_kglog_path(vs->letter);
    return true;
}

// ════════════════════════════════════════════════════════════════════
// M4：commit（§5.3）/ flush / shutdown / kglog
// ════════════════════════════════════════════════════════════════════

/// commit 之后重新打开同一路径并把句柄重新钉住（卷租约不变，句柄号会变）。
bool reopen_after_commit(volume_slot* vs)
{
    ravenfs_entity_t* fs = vs->fs;
    if (fs == nullptr) return fail_io("volume_gone", "reopen");

    living_file_t f = fs->open(g_file_path);
    if (f.err < 0) return fail_io("reopen", rc_name(-f.err));

    int64_t size = -1;
    if (!file_size(fs, f, &size)) {
        fs->close(f);
        return fail_io("file_size", "reopen");
    }

    uint32_t slot_index = 0;
    if (!handle_find_free_slot(&slot_index)) {
        fs->close(f);
        return fail_io("handle_table_full", "reopen");
    }
    uint64_t h = 0;
    if (handle_alloc(slot_index, (uint32_t)(vs->letter - 'A'), f,
                     g_file_path, &h) != handle_state::ok) {
        fs->close(f);
        return fail_io("handle_table_full", "reopen");
    }
    ++vs->open_handles;

    if (handle_hold(h, hold_owner::kshell_log) != handle_state::ok) {
        handle_free(h);
        if (vs->open_handles > 0) --vs->open_handles;
        fs->close(f);
        return fail_io("handle_hold", "reopen");
    }

    g_handle    = h;
    g_file_open = true;
    g_file_off  = (size > 0) ? (uint64_t)size : 0;
    return true;
}

/**
 * §5.3 的提交顺序：sync（位图）→ close（inode）→ sync（fr / SB）→ reopen。
 * `reopen=false` 用于关机（不再继续记录）。任何一步失败 → IO_ERROR。
 * 已在 IO_ERROR 时也可以调用：它会尽量把已写数据块的 inode 提交掉。
 */
bool commit_file(bool reopen)
{
    log_path_guard clip_guard;   // 见 g_log_path_busy：panic 侧落盘的门槛
    if (!g_file_open) return true;

    volume_slot* vs = volume_by_index(g_vol_index);
    if (vs == nullptr || vs->fs == nullptr) {
        return fail_io("volume_gone", "commit");
    }
    handle_slot* hs = nullptr;
    if (handle_lookup(g_handle, &hs) != handle_state::ok) {
        return fail_io("handle_stale", "commit");
    }

    const living_file_t f = hs->file;
    const uint64_t old_handle = g_handle;

    // ① 先落位图 / 元数据账本（顺序不能反）。
    int rc = vs->fs->sync();
    if (rc < 0) return fail_io("commit_sync", rc_name(rc));

    // ② 释放句柄钉 + 表槽：命令面的 close 拒绝钉住的句柄，这里是内部收尾。
    (void)handle_release(old_handle, hold_owner::kshell_log);
    handle_free(old_handle);
    if (vs->open_handles > 0) --vs->open_handles;
    g_handle    = 0;
    g_file_open = false;

    // ③ close = inode 唯一提交点。
    rc = vs->fs->close(f);
    if (rc < 0) return fail_io("commit_close", rc_name(rc));

    // ④ fr / SB 落盘。
    rc = vs->fs->sync();
    if (rc < 0) return fail_io("commit_sync", rc_name(rc));

    if (!reopen) return true;
    return reopen_after_commit(vs);
}

/// 把全局内核环按 `[88B header][有效前缀]` 写进一个文件（kglog 的唯一落盘实现）。
///
/// 一致性（设计方 2026-11-26 拍板 A）：**锁内拷贝快照，锁外渲染/落盘**。
/// 以前直接从活环 pwrite，写者（klog::printk / IRQ）会把正在读的字节改掉，
/// 头里的 mileage/record_count 与正文也可能跨时刻。现在 snapshot_valid()
/// 在 `kernel_ring()->lock` 内一次取出「几何 + 有效前缀线性化拷贝」，之后的
/// 头组装和 pwrite 全部基于这份拷贝，活环怎么绕都不影响本次输出。
bool dump_kernel_ring_file(volume_slot* vs, const char* path, kglog_result& out)
{
    DmesgRingBuffer_v2* ring = kernel_ring();
    if (ring == nullptr) {
        copy_str(out.reason, sizeof(out.reason), "no_ring");
        copy_str(out.detail, sizeof(out.detail), "kernel_ring");
        return false;
    }

    // 快照暂存大小 = 环几何。环未绑定（buffSize=0）或几何为 0 时不做分配。
    const DmesgRingBuffer_soul* soul = ring->get_soul();
    const uint64_t need = (soul != nullptr) ? soul->buffSize : 0;
    if (need == 0) {
        copy_str(out.reason, sizeof(out.reason), "no_ring");
        copy_str(out.detail, sizeof(out.detail), "buff_size");
        return false;
    }

    // FPA 精确分配 need 字节的暂存区；guard 保证任一返回路径都归还
    // （open / truncate / pwrite / close 失败也走同一析构）。
    struct stage_guard_t
    {
        phyaddr_t pa;
        uint64_t  bytes;
        ~stage_guard_t()
        {
            if (pa != 0 && pa != FreePagesAllocator::INVALID_ALLOC_BASE) {
                (void)FreePagesAllocator::free(pa, bytes, /*exact=*/true);
            }
        }
    };

    KURD_t alloc_kurd{};
    const phyaddr_t stage_pa = FreePagesAllocator::alloc(
        need, BUDDY_ALLOC_EXACT, page_state_t::kernel_pinned, alloc_kurd);
    if (stage_pa == 0 || stage_pa == FreePagesAllocator::INVALID_ALLOC_BASE) {
        copy_str(out.reason, sizeof(out.reason), "no_space");
        copy_str(out.detail, sizeof(out.detail), "stage_alloc");
        return false;
    }
    stage_guard_t stage_guard{ stage_pa, need };
    uint8_t* stage = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(PHYACC_VA(stage_pa)));
    __builtin_memset(stage, 0, need);

    DmesgRing_snapshot snap{};
    if (!ring->snapshot_valid(stage, need, &snap)) {
        copy_str(out.reason, sizeof(out.reason), "snapshot");
        copy_str(out.detail, sizeof(out.detail), "ring_unbound_or_too_large");
        return false;
    }

    const uint64_t valid = snap.valid;

    leave_with_log_header hdr = {};
    hdr.magic         = LEAVE_WITH_LOG_MAGIC;
    hdr.version       = LEAVE_WITH_LOG_VERSION;
    hdr.header_bytes  = sizeof(leave_with_log_header);
    hdr.payload_bytes = valid;
    hdr.total_bytes   = sizeof(leave_with_log_header) + valid;
    hdr.record_count  = snap.records;
    hdr.mileage       = snap.mileage;
    hdr.buff_size     = snap.buff_size;
    copy_str(hdr.target_uuid, sizeof(hdr.target_uuid), vs->uuid);

    living_file_t f = vs->fs->open(path);
    if (f.err < 0) {
        copy_str(out.reason, sizeof(out.reason), "file_open");
        copy_str(out.detail, sizeof(out.detail), rc_name(-f.err));
        return false;
    }

    // 创建或原地截断覆写（open 本身不截断，§4.2）。
    int rc = vs->fs->truncate(f, 0);
    if (rc < 0) {
        vs->fs->close(f);
        copy_str(out.reason, sizeof(out.reason), "truncate");
        copy_str(out.detail, sizeof(out.detail), rc_name(rc));
        return false;
    }

    // 头 + 快照正文（两段 pwrite；正文 <= 快照的有效前缀）。
    uint64_t off = 0;
    const struct { const uint8_t* p; uint64_t n; } segs[2] = {
        { reinterpret_cast<const uint8_t*>(&hdr), sizeof(hdr) },
        { stage, valid },
    };
    for (uint32_t i = 0; i < 2; ++i) {
        if (segs[i].n == 0) continue;
        const int64_t w = vs->fs->pwrite(f, segs[i].p, segs[i].n, off);
        if (w < 0 || (uint64_t)w != segs[i].n) {
            vs->fs->close(f);
            copy_str(out.reason, sizeof(out.reason), "pwrite");
            copy_str(out.detail, sizeof(out.detail),
                     (w < 0) ? rc_name(-(int)w) : "short_write");
            return false;
        }
        off += segs[i].n;
    }

    rc = vs->fs->close(f);              // close = inode 提交点（命令返回即持久）
    if (rc < 0) {
        copy_str(out.reason, sizeof(out.reason), "close");
        copy_str(out.detail, sizeof(out.detail), rc_name(rc));
        return false;
    }

    out.bytes   = off;
    out.records = snap.records;
    return true;
}

/// 挂载成功后的公共收尾：字段快照 + 第二道闸 + 目录 + 卷租约 + 日志文件。
void finish_mount(const volume_slot& slot, bool we_mounted)
{
    copy_str(g_status.win_name, sizeof(g_status.win_name), slot.win_name);
    copy_str(g_status.label, sizeof(g_status.label), slot.label);
    copy_str(g_status.uuid, sizeof(g_status.uuid), slot.uuid);
    g_status.letter = slot.letter;

    // 第二道闸：以实际 SB UUID 复查 init / panic（§2.7 第 5 条）。
    uint8_t actual[16];
    if (!uuid::parse_text(slot.uuid, actual)) {
        g_status.state = log_state::mount_failed;
        copy_str(g_status.reason, sizeof(g_status.reason), "sb_corrupt");
        copy_str(g_status.detail, sizeof(g_status.detail), "sb_uuid_text");
        if (we_mounted) umount_letter(slot.letter, false);
        return;
    }
    if (guard_hit(actual, "post_mount")) {
        g_status.state = log_state::refused_shared_volume;
        copy_str(g_status.reason, sizeof(g_status.reason), "guard_conflict");
        if (we_mounted) umount_letter(slot.letter, false);
        return;
    }

    // 目录：失败只退卷根，不把 READY 降级（§2.5）。
    const int mrc = slot.fs->mkdir(kLogDir);
    if (mrc == 0) {
        copy_str(g_status.dir, sizeof(g_status.dir), kLogDir);
        g_status.dir_fallback = false;
    } else {
        copy_str(g_status.dir, sizeof(g_status.dir), "/");
        g_status.dir_fallback = true;
    }

    // 卷租约（KR-20）。失败必须回滚本次挂载（若是我们挂的）。
    const hold_result h = volume_hold(slot.letter, hold_owner::kshell_log);
    if (!h.ok) {
        g_status.state = log_state::mount_failed;
        copy_str(g_status.reason, sizeof(g_status.reason), h.reason);
        copy_str(g_status.detail, sizeof(g_status.detail), h.detail);
        if (we_mounted) umount_letter(slot.letter, false);
        return;
    }

    g_status.hold = hold_owner::kshell_log;

    // 日志文件（M3）：失败 → IO_ERROR，并回滚租约 / 本次挂载（§7.1 第 5 条）。
    volume_slot* vs = nullptr;
    if (!volume_by_letter(slot.letter, &vs) || vs == nullptr ||
        !open_log_file(vs)) {
        volume_release(slot.letter, hold_owner::kshell_log);
        g_status.hold = hold_owner::none;
        if (we_mounted) umount_letter(slot.letter, false);
        return;
    }

    g_status.state = log_state::ready;
}

/// 从"已挂载卷表"里按 UUID 认领一个槽（`mount_uuid` 报 already_mounted 时）。
/// 只读扫描，不复制设备枚举逻辑（KR-23）。
const volume_slot* adopt_by_uuid(const uint8_t want[16])
{
    const volume_slot* table = slot_table();
    for (uint32_t i = 0; i < kSlotCount; ++i) {
        const volume_slot& s = table[i];
        if (s.state != vol_state::mounted || s.fs == nullptr) continue;
        uint8_t raw[16];
        if (!uuid::parse_text(s.uuid, raw)) continue;
        if (uuid::equal(raw, want)) return &s;
    }
    return nullptr;
}

void probe_once()
{
    reset_runtime();

    if (g_status.cfg.blob_status != 0) {
        g_status.state = log_state::disabled;
        copy_str(g_status.reason, sizeof(g_status.reason), "blob_invalid");
        copy_str(g_status.detail, sizeof(g_status.detail),
                 blob_praser::status_name(g_status.cfg.blob_status));
        return;
    }
    if (g_status.cfg.target != cfg_key::ok) {
        g_status.state = log_state::disabled;
        copy_str(g_status.reason, sizeof(g_status.reason),
                 g_status.cfg.target == cfg_key::absent ? "config_absent"
                                                        : "config_invalid");
        return;
    }

    // 第一道闸：配置层比较，命中则连枚举都不做（§2.3 第 5 条）。
    if (guard_hit(g_target_uuid, nullptr)) {
        g_status.state = log_state::refused_shared_volume;
        copy_str(g_status.reason, sizeof(g_status.reason), "guard_conflict");
        copy_str(g_status.detail, sizeof(g_status.detail), "config");
        return;
    }

    mount_result r = mount_volume_by_uuid(g_status.cfg.target_text);
    g_status.candidates = r.candidates;

    bool we_mounted = r.ok;
    if (!r.ok && strcmp_in_kernel(r.reason, "already_mounted") == 0) {
        const volume_slot* adopted = adopt_by_uuid(g_target_uuid);
        if (adopted != nullptr) {
            r.ok = true;
            r.letter = adopted->letter;
            we_mounted = false;
        }
    }

    if (!r.ok) {
        if (strcmp_in_kernel(r.reason, "no_such_uuid") == 0 ||
            strcmp_in_kernel(r.reason, "no_ctrl") == 0 ||
            strcmp_in_kernel(r.reason, "ctrl_not_ready") == 0 ||
            strcmp_in_kernel(r.reason, "no_such_disk") == 0) {
            g_status.state = log_state::no_device;
            copy_str(g_status.reason, sizeof(g_status.reason), r.reason);
        } else if (strcmp_in_kernel(r.reason, "bad_uuid") == 0) {
            g_status.state = log_state::disabled;
            copy_str(g_status.reason, sizeof(g_status.reason), "config_invalid");
        } else if (strcmp_in_kernel(r.reason, "probe_io") == 0) {
            g_status.state = log_state::mount_failed;
            copy_str(g_status.reason, sizeof(g_status.reason), "blk_error");
        } else if (strcmp_in_kernel(r.reason, "probe_magic") == 0 ||
                   strcmp_in_kernel(r.reason, "probe_version") == 0) {
            g_status.state = log_state::mount_failed;
            copy_str(g_status.reason, sizeof(g_status.reason), "not_ravenfs");
        } else if (strcmp_in_kernel(r.reason, "unsupported_lbs") == 0) {
            g_status.state = log_state::mount_failed;
            copy_str(g_status.reason, sizeof(g_status.reason),
                     "unsupported_ctrl");
        } else if (has_prefix(r.reason, "mount_rc_")) {
            g_status.state = log_state::mount_failed;
            copy_str(g_status.reason, sizeof(g_status.reason), "sb_corrupt");
        } else {
            g_status.state = log_state::mount_failed;
            copy_str(g_status.reason, sizeof(g_status.reason), r.reason);
        }
        copy_str(g_status.detail, sizeof(g_status.detail), r.detail);
        return;
    }

    const volume_slot* slot = slot_for_letter(r.letter);
    if (slot == nullptr || slot->state != vol_state::mounted ||
        slot->fs == nullptr) {
        g_status.state = log_state::mount_failed;
        copy_str(g_status.reason, sizeof(g_status.reason), "volume_gone");
        if (we_mounted) umount_letter(r.letter, false);
        return;
    }

    finish_mount(*slot, we_mounted);
}

/// 启动 / 失败重试共用的一行提示（§2.4：状态 + 屏幕一行 + KURD 至少一路）。
void banner()
{
    switch (g_status.state) {
    case log_state::ready:
        klog::printk(klog::level::INFO,
                     "kshell_log: state=READY letter=%c win=%s uuid=%s dir=%s "
                     "hold=%s file=%s size=%llu\n",
                     g_status.letter, g_status.win_name, g_status.uuid,
                     g_status.dir, hold_owner_name(g_status.hold),
                     g_status.file_path[0] != '\0' ? g_status.file_path : "-",
                     (unsigned long long)g_status.file_size);
        break;
    case log_state::disabled:
        if (g_status.cfg.target == cfg_key::absent &&
            g_status.cfg.blob_status == 0) {
            break;                    // 正常默认关，不刷屏
        }
        klog::printk(klog::level::WARNING,
                     "kshell_log: state=DISABLED reason=%s detail=%s\n",
                     g_status.reason, g_status.detail);
        break;
    case log_state::refused_shared_volume:
        klog::printk(klog::level::ERROR,
                     "kshell_log: state=REFUSED_SHARED_VOLUME conflict=%s "
                     "target=%s\n",
                     g_status.conflict, g_status.cfg.target_text);
        break;
    case log_state::no_device:
        klog::printk(klog::level::WARNING,
                     "kshell_log: state=NO_DEVICE target=%s reason=%s\n",
                     g_status.cfg.target_text, g_status.reason);
        break;
    case log_state::mount_failed:
        klog::printk(klog::level::ERROR,
                     "kshell_log: state=MOUNT_FAILED reason=%s detail=%s\n",
                     g_status.reason, g_status.detail);
        break;
    case log_state::io_error:
        klog::printk(klog::level::ERROR,
                     "kshell_log: state=IO_ERROR reason=%s detail=%s\n",
                     g_status.reason, g_status.detail);
        break;
    }
}

/// 把静态运行期状态刷进 `status_view`（`log status` 的读侧）。
void refresh_runtime()
{
    if (g_ring != nullptr) {
        const DmesgRingBuffer_soul* soul = g_ring->get_soul();
        g_status.ring_attached = true;
        g_status.p_mileage = soul->accumulate_mileage;
        g_status.c_mileage = g_c_mileage;
        g_status.undrained_bytes =
            (soul->accumulate_mileage > g_c_mileage)
                ? (soul->accumulate_mileage - g_c_mileage)
                : 0;
    } else {
        g_status.ring_attached = false;
        g_status.p_mileage = 0;
        g_status.c_mileage = 0;
        g_status.undrained_bytes = 0;
    }
    g_status.file_open      = g_file_open;
    g_status.file_size      = g_file_off;
    g_status.handle         = g_handle;
    g_status.records_written = g_records_written;
    g_status.records_dropped = g_records_dropped;
    g_status.records_before_ready = g_records_before_ready;
    if (g_salt_text[0] != '\0') {
        copy_str(g_status.salt, sizeof(g_status.salt), g_salt_text);
    }
    if (g_file_path[0] != '\0') {
        copy_str(g_status.file_path, sizeof(g_status.file_path), g_file_path);
    }
}

} // namespace

const char* state_name(log_state s)
{
    switch (s) {
    case log_state::disabled:               return "DISABLED";
    case log_state::no_device:              return "NO_DEVICE";
    case log_state::refused_shared_volume:  return "REFUSED_SHARED_VOLUME";
    case log_state::mount_failed:           return "MOUNT_FAILED";
    case log_state::ready:                  return "READY";
    case log_state::io_error:               return "IO_ERROR";
    }
    return "?";
}

const char* cfg_key_name(cfg_key k)
{
    switch (k) {
    case cfg_key::absent:  return "absent";
    case cfg_key::invalid: return "invalid";
    case cfg_key::ok:      return "ok";
    }
    return "?";
}

void attach_ring(DmesgRingBuffer_v2* ring)
{
    if (ring == g_ring) return;
    g_ring = ring;
    g_c_mileage = (ring != nullptr) ? ring->get_soul()->accumulate_mileage : 0;
}

void boot_probe()
{
    if (g_probed) return;
    g_probed = true;
    g_status.probed = true;

    load_config();
    probe_once();
    banner();
}

void mount_now()
{
    log_path_guard clip_guard;   // 见 g_log_path_busy：panic 侧落盘的门槛
    if (!g_probed) {
        boot_probe();
        return;
    }
    // READY 幂等；IO_ERROR 是运行期终态（§6：只允许在 READY/IO_ERROR 之前重试）；
    // DISABLED / REFUSED 是配置层终态，重试不会改变结果（§2.2）。
    if (g_status.state == log_state::ready ||
        g_status.state == log_state::io_error ||
        g_status.state == log_state::disabled ||
        g_status.state == log_state::refused_shared_volume) {
        return;
    }

    load_config();
    probe_once();
    banner();
}

const status_view& status()
{
    refresh_runtime();
    return g_status;
}

bool target_uuid(uint8_t out[16])
{
    if (out == nullptr) return false;
    load_config();
    if (g_status.cfg.target != cfg_key::ok) return false;
    for (uint32_t i = 0; i < 16; ++i) out[i] = g_target_uuid[i];
    return true;
}

bool panic_target_uuid(uint8_t out[16])
{
    if (out == nullptr) return false;
    load_config();
    if (g_status.cfg.panic != cfg_key::ok) return false;
    for (uint32_t i = 0; i < 16; ++i) out[i] = g_panic_uuid[i];
    return true;
}

// ════════════════════════════════════════════════════════════════════
// M4：提交 / 关机 / kglog
// ════════════════════════════════════════════════════════════════════

char* default_kglog_path = nullptr;

int lease_letter()
{
    if (g_status.hold != hold_owner::none && g_status.letter != 0) {
        return (int)g_status.letter;
    }
    return 0;
}

flush_result flush_now()
{
    flush_result r{};
    if (g_status.state != log_state::ready || !g_file_open) {
        copy_str(r.reason, sizeof(r.reason),
                 (g_status.state == log_state::io_error) ? "io_error" : "not_ready");
        copy_str(r.detail, sizeof(r.detail), state_name(g_status.state));
        return r;
    }

    if (!drain_now()) {
        copy_str(r.reason, sizeof(r.reason), g_status.reason);
        copy_str(r.detail, sizeof(r.detail), g_status.detail);
        return r;
    }
    if (!commit_file(true)) {
        copy_str(r.reason, sizeof(r.reason), g_status.reason);
        copy_str(r.detail, sizeof(r.detail), g_status.detail);
        return r;
    }

    r.ok     = true;
    r.bytes  = g_file_off;
    r.handle = g_handle;
    return r;
}

// ════════════════════════════════════════════════════════════════════
// panic 路径专用：把 kshell 环 drain + commit 到 kernel 日志卷
//
// 为什么需要（2026-12-07 LpVice 实机事故）：`kshell rdmsr 0x60` 触发 #GP，
// 整机 panic 后卷上的 `kshell_log_*.txt` 停在 **0 字节** —— 环里最后 7.7 KB
// 只在内存里。原因是 inode 只有 close 才提交（`log flush` 的语义），而 kshell
// 每轮只做 drain、不做 commit；panic 又不会等命令边界。结果「最后的遗言」
// 只能从 8.3 GB 的 vmcore 里挖，SUT 侧没有可直接 scp 的文本。
//
// 契约（三条，违反即视为该 commit 未完成）：
//   ① 只在 g_log_path_busy == 0 时动手 —— 任何核在日志/NVMe 路径上时一律跳过，
//      否则 panic 里自锁或等被门闩停住的核 = 连转储都跑不出来；
//   ② 失败即返回 false，**不重试、不改状态机**（panic 现场不是修日志的地方）；
//   ③ 由 panic_v2 在「世界已经安静、尚未跳蹦床」那一刻调用一次。
// ════════════════════════════════════════════════════════════════════
extern "C" bool rfs_log_panic_flush_best_effort(uint64_t* out_bytes)
{
    if (out_bytes != nullptr) *out_bytes = 0;
    if (__atomic_load_n(&g_log_path_busy, __ATOMIC_RELAXED) != 0) return false;
    if (g_status.state != log_state::ready || !g_file_open)       return false;
    if (rfs_trimmed::dump_busy_letter() != 0)                     return false;

    const flush_result r = flush_now();
    if (r.ok && out_bytes != nullptr) *out_bytes = r.bytes;
    return r.ok;
}

shutdown_result shutdown_finalize()
{
    shutdown_result r{};
    r.state_before = g_status.state;
    copy_str(r.uuid, sizeof(r.uuid), g_status.uuid);

    // ① READY 才 drain；② commit（不 reopen）：
    //    即使已 IO_ERROR，也要尽量把已写数据块的 inode 提交掉（close 是提交点）。
    if (g_status.state == log_state::ready) {
        r.drained = drain_now();
    } else {
        r.drained = true;
    }
    if (g_file_open) {
        r.committed = commit_file(false);
    } else {
        r.committed = true;
    }
    r.bytes = g_file_off;
    copy_str(r.file_path, sizeof(r.file_path), g_file_path);

    if (!r.committed && r.reason[0] == '\0') {
        copy_str(r.reason, sizeof(r.reason), g_status.reason);
        copy_str(r.detail, sizeof(r.detail), g_status.detail);
    }

    // ③ 释放卷租约（必须先于 umount；否则 umount 以 volume_held 拒绝自己）。
    const char letter = g_status.letter;
    if (letter != 0 && g_status.hold != hold_owner::none) {
        const hold_result hr = volume_release(letter, hold_owner::kshell_log);
        r.lease_released = hr.ok;
        if (!hr.ok && r.reason[0] == '\0') {
            copy_str(r.reason, sizeof(r.reason), hr.reason);
            copy_str(r.detail, sizeof(r.detail), hr.detail);
        }
    } else {
        r.lease_released = true;
    }
    g_status.hold = hold_owner::none;

    // ④ umount：这是本 boot 内唯一卸载点（D13 / KR-09）。
    if (letter != 0) {
        const umount_result u = umount_letter(letter, false);
        r.unmounted = u.ok;
        if (!u.ok && r.reason[0] == '\0') {
            copy_str(r.reason, sizeof(r.reason), u.reason);
            copy_str(r.detail, sizeof(r.detail), u.detail);
        }
    } else {
        r.unmounted = true;
    }

    // ⑤ 状态归 DISABLED：READY 的唯一出口，也是 exit 守卫放行的依据。
    reset_runtime();
    g_status.state = log_state::disabled;
    copy_str(g_status.reason, sizeof(g_status.reason), "shutdown");
    default_kglog_path = nullptr;
    g_kglog_default[0] = '\0';
    return r;
}

kglog_result kglog_now(const char* spec)
{
    log_path_guard clip_guard;   // 见 g_log_path_busy：panic 侧落盘的门槛
    kglog_result r{};
    if (spec == nullptr || spec[0] == '\0') {
        spec = default_kglog_path;
        if (spec == nullptr) {
            copy_str(r.reason, sizeof(r.reason), "no_default");
            copy_str(r.detail, sizeof(r.detail), "kshell_log not ready");
            return r;
        }
    }

    // 只接受 `<X:><abs path>`：盘符 + 冒号 + 卷内绝对路径。
    if (!(spec[0] >= 'A' && spec[0] <= 'Z') || spec[1] != ':' || spec[2] != '/') {
        copy_str(r.reason, sizeof(r.reason), "bad_path");
        copy_str(r.detail, sizeof(r.detail), "want <X:>/abs");
        return r;
    }
    const char letter = spec[0];
    char path[96];
    copy_str(path, sizeof(path), spec + 2);
    set_text(r.path, sizeof(r.path), "%c:%s", letter, path);

    volume_slot* vs = nullptr;
    if (!volume_by_letter(letter, &vs) || vs == nullptr ||
        vs->state != vol_state::mounted || vs->fs == nullptr) {
        copy_str(r.reason, sizeof(r.reason), "volume_not_mounted");
        copy_str(r.detail, sizeof(r.detail), "kglog target");
        return r;
    }
    if (!volume_check_alive(vs)) {
        copy_str(r.reason, sizeof(r.reason), "dead_volume");
        copy_str(r.detail, sizeof(r.detail), "kglog target");
        return r;
    }

    if (!dump_kernel_ring_file(vs, path, r)) {
        return r;
    }
    r.ok = true;
    return r;
}

} // namespace rfs_log

// ════════════════════════════════════════════════════════════════════
// 供 kshell_v2 调用的链接名（utils 层不包含 FS 头）
// ════════════════════════════════════════════════════════════════════

void rfs_log_attach_ring(DmesgRingBuffer_v2* ring)
{
    rfs_log::attach_ring(ring);
}

void rfs_log_boot_probe()
{
    rfs_log::boot_probe();
}

int rfs_log_ring_guard(uint32_t body_len)
{
    using namespace rfs_log;

    if (g_ring == nullptr) return 1;

    // 非 READY：只入环，不落盘；IO_ERROR 起停止接受新记录（KR-13）。
    if (g_status.state != log_state::ready || !g_file_open) {
        if (g_status.state == log_state::io_error) {
            ++g_records_dropped;
            return 0;
        }
        ++g_records_before_ready;
        return 1;
    }

    const DmesgRingBuffer_soul* soul = g_ring->get_soul();
    const uint64_t size = soul->buffSize;
    if (size == 0) return 1;

    const uint64_t p = soul->accumulate_mileage;
    const uint64_t span = (align8(p) - p) + kRecHeadBytes + body_len;
    const uint64_t used = (p > g_c_mileage) ? (p - g_c_mileage) : 0;

    if (used + span <= size) return 1;

    // dump 线程在跑：日志卷零写，不做追尾 drain；环满时**丢新记录**而不是
    // 让环覆盖旧记录（覆盖会让后端 C 游标失效，收尸后 drain 必报 ring_desync）。
    // 正常情况下 dump 线程自己的行走私有环，这里的记录只来自 kshell/其它线程。
    if (rfs_trimmed::dump_busy_letter() != 0) {
        ++g_records_dropped;
        return 0;
    }

    // 追尾：先 drain 腾空间（同步；命令延迟含落盘时间，NR-03 已接受）。
    if (!drain_now()) {
        ++g_records_dropped;
        return 0;
    }
    const uint64_t p2 = soul->accumulate_mileage;
    const uint64_t used2 = (p2 > g_c_mileage) ? (p2 - g_c_mileage) : 0;
    if (used2 + span > size) {
        // 单条记录比整环还大：P3 要求生产端拆分；这里拒绝并显式报错。
        fail_io("record_too_large", "ring_guard");
        ++g_records_dropped;
        return 0;
    }
    return 1;
}

void rfs_log_ring_slice_done()
{
    // dump 期间推迟落盘：日志卷在整个转储窗口零写（命令边界也不 drain）。
    if (rfs_trimmed::dump_busy_letter() != 0) return;
    (void)rfs_log::drain_now();
}

int rfs_log_lease_letter()
{
    return rfs_log::lease_letter();
}
